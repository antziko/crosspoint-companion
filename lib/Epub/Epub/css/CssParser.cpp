#include "CssParser.h"

#include <Arduino.h>
#include <Logging.h>
#include <Memory.h>
#include <SdDebugLog.h>
#include <esp_heap_caps.h>

#include <algorithm>
#include <array>
#include <cctype>
#include <cstring>
#include <string_view>

namespace {

// Stack-allocated string buffer to avoid heap reallocations during parsing
// Provides string-like interface with fixed capacity
struct StackBuffer {
  static constexpr size_t CAPACITY = 1024;
  char data[CAPACITY];
  size_t len = 0;

  void push_back(char c) {
    if (len < CAPACITY - 1) {
      data[len++] = c;
    }
  }

  void clear() { len = 0; }
  bool empty() const { return len == 0; }
  size_t size() const { return len; }

  // Get string view of current content (zero-copy)
  std::string_view view() const { return std::string_view(data, len); }

  // Convert to string for passing to functions (single allocation)
  std::string str() const { return std::string(data, len); }
};

// Buffer size for reading CSS files
constexpr size_t READ_BUFFER_SIZE = 512;

// @font-face rules kept per book; each holds a short source path.
constexpr size_t MAX_FONT_FACES = 32;
constexpr size_t MAX_FONT_FACE_HREF = 255;

// Strip surrounding whitespace and one pair of matching quotes.
std::string_view unquoteCss(std::string_view s) {
  const auto trim = [](std::string_view v) {
    while (!v.empty() && (v.front() == ' ' || v.front() == '\t' || v.front() == '\n' || v.front() == '\r')) {
      v.remove_prefix(1);
    }
    while (!v.empty() && (v.back() == ' ' || v.back() == '\t' || v.back() == '\n' || v.back() == '\r')) {
      v.remove_suffix(1);
    }
    return v;
  };
  s = trim(s);
  if (s.size() >= 2 && (s.front() == '"' || s.front() == '\'') && s.back() == s.front()) {
    s = trim(s.substr(1, s.size() - 2));
  }
  return s;
}

// Hash of the first family in a lowercased font-family list; 0 for a generic family or keyword,
// which leaves the text in the reader font.
uint32_t firstFontFamily(const std::string_view value) {
  const size_t comma = value.find(',');
  const std::string_view name = unquoteCss(comma == std::string_view::npos ? value : value.substr(0, comma));
  constexpr std::string_view GENERIC[] = {"serif",   "sans-serif", "monospace", "cursive",  "fantasy",
                                          "inherit", "initial",    "unset",     "system-ui"};
  if (name.empty()) return 0;
  for (const std::string_view generic : GENERIC) {
    if (name == generic) return 0;
  }
  return CssParser::hashFontFamily(name);
}

bool endsWithIgnoringCase(const std::string_view s, const std::string_view suffix) {
  if (s.size() < suffix.size()) return false;
  for (size_t i = 0; i < suffix.size(); ++i) {
    if (std::tolower(static_cast<unsigned char>(s[s.size() - suffix.size() + i])) != suffix[i]) return false;
  }
  return true;
}

// initial-letter beyond this many lines is clamped (the layout spans at most 4).
constexpr int MAX_INITIAL_LETTER = 6;

// Maximum number of CSS rules to store in the selector map
// Prevents unbounded memory growth from pathological CSS files
constexpr size_t MAX_RULES = 1500;

// Largest-free-block floor (bytes) required before storing another rule into the deque. A deque
// insert allocates at most one small chunk plus the entry's string copy, so this is generous
// headroom; below it, parsing stops gracefully instead of aborting on a failed `new` (X3, fragmented
// heap). See processRuleBlockWithStyle. (Was a vector-growth pre-check; the deque removed the large
// contiguous reallocation that used to be the fragmentation source.)
constexpr size_t CSS_GROWTH_HEAP_MARGIN = 6 * 1024;

// Minimum free heap required to apply CSS during rendering.
// resolveStyle() is allocation-light: CssStyle is a pure POD (enums + CssLength),
// so applyOver() and every copy touch zero heap. The only transient allocations are
// a couple of short (SSO-eligible) std::strings plus a small splitWhitespace() vector
// when the element carries a class attribute -- well under 1KB in practice. This gate
// exists solely to skip that work before a genuine OOM-abort of those small strings
// (bare `new` aborts under -fno-exceptions), NOT as a general low-heap proxy.
//
// Sized at 4KB: still 4x the real transient, and deliberately far below where a chapter build
// actually runs. Every byte above the true requirement is harm, because tripping this gate does
// not degrade gracefully -- resolveStyle() returns an EMPTY style for every element, the chapter
// lays out completely unstyled, and Section then CACHES that layout, so one transient dip
// unstyles the chapter permanently. The previous 16KB assumed "mid-build free heap sits
// ~41-48KB"; an X3 with SD fonts installed sits far lower (observed: 62KB at BUILD-START, minus
// the build's own ~28KB reserve, minus the SD-font mini-bitmap caches loading mid-build =
// 10,960 free), so the gate tripped on ordinary books and every one of them rendered with no
// CSS at all.
constexpr size_t MIN_FREE_HEAP_FOR_CSS = 4 * 1024;

// Heap the rule store may consume while loadFromCache() populates it. A CSS-heavy book's stylesheet
// is 200+ large CssStyle entries (~60KB), and loadFromCache() runs INSIDE a section build
// (Section::startBuild -> getCssParser()->loadFromCache()), AFTER the build's pre-parse floor gate.
// Without a cap the full stylesheet loads, consumes the heap the layout needs, and the section builds
// 0 pages -- the reader then shows "Out of bounds" (no page to display).
//
// This is measured as ACTUAL consumption (free heap at entry minus free heap now), not as an absolute
// floor the heap must stay above. The absolute-floor version of this gate was the bug: it reserved a
// fixed 24KB largest contiguous block, which a fragmented X3 heap never has, so the check tripped
// before rule 0 and every book silently rendered with ZERO stylesheet rules ("cache-load reserve
// bail: rules=0/52 free=62388 largest=17396" -- free was never the problem). Those same builds then
// completed fine with 156/33/39 pages, so the reserve bought nothing and cost the whole stylesheet.
// Budgeting consumption bounds the harm CSS can do to the layout that follows -- which is all the
// reserve was ever trying to do -- while being immune to whatever fragmentation already existed.
// 12KB: a normal 52-rule stylesheet costs ~7KB (~130B/rule, see processRuleBlockWithStyle), so it
// loads complete; the pathological 200+-rule case still gets capped. Rules past the budget are
// dropped (partial CSS -- still readable). Applied only on the cache path, which runs during builds
// -- NOT the stream path, which can run standalone during initial metadata caching and must be free
// to store the full stylesheet into the cache.
// PSRAM boards have the heap to spare, so a 100+-rule calibre stylesheet keeps its late-sorting rules.
#ifdef BOARD_HAS_PSRAM
constexpr size_t CSS_CACHE_BYTE_BUDGET = 64 * 1024;
#else
constexpr size_t CSS_CACHE_BYTE_BUDGET = 12 * 1024;
#endif

// Rules always loaded before the budget above is allowed to stop the load. Guarantees that a small
// stylesheet is never truncated to nothing by a transient heap dip mid-load; the hard largest-block
// floor (CSS_GROWTH_HEAP_MARGIN) still applies from rule 0, so this cannot drive an OOM abort.
constexpr size_t CSS_MIN_RULES = 16;

// Maximum length for a single selector string
// Prevents parsing of extremely long or malformed selectors
constexpr size_t MAX_SELECTOR_LENGTH = 256;

// Check if character is CSS whitespace
bool isCssWhitespace(const char c) { return c == ' ' || c == '\t' || c == '\n' || c == '\r' || c == '\f'; }

std::string_view stripTrailingImportant(std::string_view value) {
  constexpr std::string_view IMPORTANT = "!important";

  while (!value.empty() && isCssWhitespace(value.back())) {
    value.remove_suffix(1);
  }

  if (value.size() < IMPORTANT.size()) {
    return value;
  }

  const size_t suffixPos = value.size() - IMPORTANT.size();
  if (value.substr(suffixPos) != IMPORTANT) {
    return value;
  }

  value.remove_suffix(IMPORTANT.size());
  while (!value.empty() && isCssWhitespace(value.back())) {
    value.remove_suffix(1);
  }
  return value;
}

// Calls fn(token) for each space-separated token of an already-normalized value.
template <typename Fn>
void forEachSpaceToken(const std::string_view value, Fn&& fn) {
  size_t start = 0;
  while (start < value.size()) {
    size_t end = value.find(' ', start);
    if (end == std::string_view::npos) end = value.size();
    if (end > start) fn(value.substr(start, end - start));
    start = end + 1;
  }
}

// CSS pixels for a border width token (thin/medium/thick or a length); false if not a width.
bool interpretBorderWidth(const std::string_view token, uint8_t& out) {
  static constexpr std::string_view KEYWORDS[] = {"thin", "medium", "thick"};
  for (uint8_t i = 0; i < std::size(KEYWORDS); ++i) {
    if (token == KEYWORDS[i]) {
      out = i + 1;
      return true;
    }
  }
  size_t unitStart = 0;
  float number = 0.0f;
  float scale = 0.0f;  // > 0 once past the decimal point
  bool digits = false;
  for (; unitStart < token.size(); ++unitStart) {
    const char c = token[unitStart];
    if (c >= '0' && c <= '9') {
      digits = true;
      if (scale > 0.0f) {
        number += static_cast<float>(c - '0') * scale;
        scale *= 0.1f;
      } else {
        number = number * 10.0f + static_cast<float>(c - '0');
      }
    } else if (c == '.' && scale == 0.0f) {
      scale = 0.1f;
    } else {
      break;
    }
  }
  if (!digits) return false;
  const std::string_view unit = token.substr(unitStart);
  if (unit == "pt") {
    number = number * 4.0f / 3.0f;
  } else if (unit == "em" || unit == "rem") {
    number *= 16.0f;
  } else if (!unit.empty() && unit != "px") {
    return false;
  }
  // Hairlines stay visible; very thick borders are capped.
  out = number <= 0.0f ? 0 : static_cast<uint8_t>(std::clamp(number + 0.5f, 1.0f, 16.0f));
  return true;
}

bool interpretBorderStyle(const std::string_view token, CssBorderStyle& out) {
  if (token == "none" || token == "hidden") {
    out = CssBorderStyle::None;
  } else if (token == "solid" || token == "groove" || token == "ridge" || token == "inset" || token == "outset") {
    out = CssBorderStyle::Solid;
  } else if (token == "double") {
    out = CssBorderStyle::Double;
  } else if (token == "dotted") {
    out = CssBorderStyle::Dotted;
  } else if (token == "dashed") {
    out = CssBorderStyle::Dashed;
  } else {
    return false;
  }
  return true;
}

// "1px solid #000" -> width and style; colours are ignored (borders draw black).
CssBorderSide interpretBorderShorthand(const std::string_view value) {
  CssBorderSide side;
  bool hasWidth = false;
  forEachSpaceToken(value, [&](const std::string_view token) {
    uint8_t width = 0;
    CssBorderStyle style = CssBorderStyle::None;
    if (interpretBorderWidth(token, width)) {
      side.width = width;
      hasWidth = true;
    } else if (interpretBorderStyle(token, style)) {
      side.style = style;
    }
  });
  if (!hasWidth) side.width = 2;  // medium
  return side;
}

int hexNibble(const char c) {
  if (c >= '0' && c <= '9') return c - '0';
  return c >= 'a' && c <= 'f' ? c - 'a' + 10 : -1;
}

// Perceived brightness (0-255) of the first colour in a background value, or -1.
int colorLuminance(const std::string_view value) {
  const auto luminance = [](const int r, const int g, const int b) { return (r * 299 + g * 587 + b * 114) / 1000; };
  const size_t rgb = value.find("rgb");
  if (rgb != std::string_view::npos) {
    int channels[3] = {};
    int count = 0;
    int current = -1;
    for (size_t i = value.find('(', rgb); i != std::string_view::npos && i < value.size() && count < 3; ++i) {
      if (value[i] >= '0' && value[i] <= '9') {
        current = (current < 0 ? 0 : current * 10) + (value[i] - '0');
      } else if (current >= 0) {
        channels[count++] = value[i] == '%' ? current * 255 / 100 : std::min(current, 255);
        current = -1;
      }
    }
    return count == 3 ? luminance(channels[0], channels[1], channels[2]) : -1;
  }

  struct Named {
    std::string_view name;
    int luminance;
  };
  static constexpr Named NAMED[] = {
      {"white", 255},   {"whitesmoke", 245}, {"gainsboro", 220},   {"lightgray", 211}, {"lightgrey", 211},
      {"silver", 192},  {"darkgray", 169},   {"darkgrey", 169},    {"gray", 128},      {"grey", 128},
      {"dimgray", 105}, {"dimgrey", 105},    {"black", 0},         {"ivory", 254},     {"beige", 243},
      {"linen", 244},   {"lavender", 235},   {"transparent", 255},
  };
  int result = -1;
  forEachSpaceToken(value, [&](const std::string_view token) {
    if (result >= 0) return;
    if (token.size() > 1 && token[0] == '#') {
      const std::string_view hex = token.substr(1);
      int c[3] = {-1, -1, -1};
      if (hex.size() == 3 || hex.size() == 4) {
        for (int i = 0; i < 3; ++i) c[i] = hexNibble(hex[i]) < 0 ? -1 : hexNibble(hex[i]) * 17;
      } else if (hex.size() == 6 || hex.size() == 8) {
        for (int i = 0; i < 3; ++i) {
          const int hi = hexNibble(hex[2 * i]);
          const int lo = hexNibble(hex[2 * i + 1]);
          c[i] = hi < 0 || lo < 0 ? -1 : hi * 16 + lo;
        }
      }
      if (c[0] >= 0 && c[1] >= 0 && c[2] >= 0) result = luminance(c[0], c[1], c[2]);
      return;
    }
    for (const Named& named : NAMED) {
      if (token == named.name) {
        result = named.luminance;
        return;
      }
    }
  });
  return result;
}

// Light backgrounds shade the box; white is invisible on paper, and dark ones are skipped
// because the text inside stays black.
bool interpretShade(const std::string_view value) {
  const int luminance = colorLuminance(value);
  return luminance >= 128 && luminance < 240;
}

// border, border-width, border-style, border-<side>, border-<side>-width, border-<side>-style.
// Colours are ignored. Returns false for a name that is not one of these.
bool parseBorderDeclaration(const std::string_view name, const std::string_view value, CssStyle& style) {
  CssBorderSide* sides[4] = {&style.borderTop, &style.borderRight, &style.borderBottom, &style.borderLeft};
  const auto markDefined = [&style](const size_t side, const bool width, const bool borderStyle) {
    if (width) style.borderWidthsDefined |= 1u << side;
    if (borderStyle) style.borderStylesDefined |= 1u << side;
    if (side == 0) style.defined.borderTop = 1;
    if (side == 1) style.defined.borderRight = 1;
    if (side == 2) style.defined.borderBottom = 1;
    if (side == 3) style.defined.borderLeft = 1;
  };
  if (name == "border") {
    const CssBorderSide side = interpretBorderShorthand(value);
    for (size_t i = 0; i < 4; ++i) {
      *sides[i] = side;
      markDefined(i, true, true);
    }
    return true;
  }
  // border-width / border-style take 1-4 edge values (top, right, bottom, left).
  const bool edgeWidths = name == "border-width";
  if (edgeWidths || name == "border-style") {
    std::string_view tokens[4];
    size_t count = 0;
    forEachSpaceToken(value, [&](const std::string_view token) {
      if (count < 4) tokens[count++] = token;
    });
    if (count == 0) return true;
    const size_t source[4] = {0, count >= 2 ? 1u : 0u, count >= 3 ? 2u : 0u, count >= 4 ? 3u : (count >= 2 ? 1u : 0u)};
    for (size_t i = 0; i < 4; ++i) {
      const std::string_view token = tokens[source[i]];
      if (edgeWidths ? interpretBorderWidth(token, sides[i]->width) : interpretBorderStyle(token, sides[i]->style)) {
        markDefined(i, edgeWidths, !edgeWidths);
      }
    }
    return true;
  }
  static constexpr std::string_view PREFIX = "border-";
  static constexpr std::string_view SIDE_NAMES[] = {"top", "right", "bottom", "left"};
  if (name.size() <= PREFIX.size() || name.substr(0, PREFIX.size()) != PREFIX) return false;
  const std::string_view rest = name.substr(PREFIX.size());
  for (size_t i = 0; i < 4; ++i) {
    if (rest.substr(0, SIDE_NAMES[i].size()) != SIDE_NAMES[i]) continue;
    const std::string_view suffix = rest.substr(SIDE_NAMES[i].size());
    if (suffix.empty()) {
      *sides[i] = interpretBorderShorthand(value);
      markDefined(i, true, true);
    } else if (suffix == "-width") {
      if (interpretBorderWidth(value, sides[i]->width)) markDefined(i, true, false);
    } else if (suffix == "-style") {
      if (interpretBorderStyle(value, sides[i]->style)) markDefined(i, false, true);
    } else {
      return false;
    }
    return true;
  }
  return false;
}

}  // anonymous namespace

// String utilities implementation

std::string CssParser::normalized(const std::string& s) {
  std::string result;
  result.reserve(s.size());

  bool inSpace = true;  // Start true to skip leading space
  for (const char c : s) {
    if (isCssWhitespace(c)) {
      if (!inSpace) {
        result.push_back(' ');
        inSpace = true;
      }
    } else {
      result.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(c))));
      inSpace = false;
    }
  }

  // Remove trailing space
  while (!result.empty() && (result.back() == ' ' || result.back() == '\n')) {
    result.pop_back();
  }
  return result;
}

void CssParser::normalizedInto(const std::string& s, std::string& out) {
  out.clear();
  out.reserve(s.size());

  bool inSpace = true;  // Start true to skip leading space
  for (const char c : s) {
    if (isCssWhitespace(c)) {
      if (!inSpace) {
        out.push_back(' ');
        inSpace = true;
      }
    } else {
      out.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(c))));
      inSpace = false;
    }
  }

  if (!out.empty() && out.back() == ' ') {
    out.pop_back();
  }
}

std::vector<std::string> CssParser::splitOnChar(const std::string& s, const char delimiter) {
  std::vector<std::string> parts;
  size_t start = 0;

  for (size_t i = 0; i <= s.size(); ++i) {
    if (i == s.size() || s[i] == delimiter) {
      std::string part = s.substr(start, i - start);
      std::string trimmed = normalized(part);
      if (!trimmed.empty()) {
        parts.push_back(trimmed);
      }
      start = i + 1;
    }
  }
  return parts;
}

std::vector<std::string> CssParser::splitWhitespace(const std::string& s) {
  std::vector<std::string> parts;
  size_t start = 0;
  bool inWord = false;

  for (size_t i = 0; i <= s.size(); ++i) {
    const bool isSpace = i == s.size() || isCssWhitespace(s[i]);
    if (isSpace && inWord) {
      parts.push_back(s.substr(start, i - start));
      inWord = false;
    } else if (!isSpace && !inWord) {
      start = i;
      inWord = true;
    }
  }
  return parts;
}

// Property value interpreters

CssTextAlign CssParser::interpretAlignment(const std::string& val) {
  const std::string v = normalized(val);

  if (v == "left" || v == "start") return CssTextAlign::Left;
  if (v == "right" || v == "end") return CssTextAlign::Right;
  if (v == "center") return CssTextAlign::Center;
  if (v == "justify") return CssTextAlign::Justify;

  return CssTextAlign::Left;
}

CssFontStyle CssParser::interpretFontStyle(const std::string& val) {
  const std::string v = normalized(val);

  if (v == "inherit") return CssFontStyle::Inherit;
  if (v == "italic" || v == "oblique") return CssFontStyle::Italic;
  return CssFontStyle::Normal;
}

CssFontWeight CssParser::interpretFontWeight(const std::string& val) {
  const std::string v = normalized(val);

  if (v == "inherit") return CssFontWeight::Inherit;
  // Named values
  if (v == "bold" || v == "bolder") return CssFontWeight::Bold;
  if (v == "normal" || v == "lighter") return CssFontWeight::Normal;

  // Numeric values: 100-900. With only regular and bold faces, CSS font matching resolves
  // weights above 500 to the heavier face, so 600 (semibold) is bold, as in browsers.
  char* endPtr = nullptr;
  const long numericWeight = std::strtol(v.c_str(), &endPtr, 10);

  // If we parsed a number and consumed the whole string
  if (endPtr != v.c_str() && *endPtr == '\0') {
    return numericWeight >= 600 ? CssFontWeight::Bold : CssFontWeight::Normal;
  }

  return CssFontWeight::Normal;
}

CssTextDecoration CssParser::interpretDecoration(const std::string& val) {
  const std::string v = normalized(val);

  // text-decoration can have multiple space-separated values. Detect underline and
  // line-through independently (upstream #2397 added line-through); "none" wins nothing
  // to combine, so an absent keyword simply leaves that bit clear.
  CssTextDecoration result = CssTextDecoration::None;
  if (v.find("underline") != std::string::npos) {
    result = result | CssTextDecoration::Underline;
  }
  if (v.find("line-through") != std::string::npos) {
    result = result | CssTextDecoration::LineThrough;
  }
  return result;
}

CssLength CssParser::interpretLength(const std::string& val) {
  CssLength result;
  tryInterpretLength(val, result);
  return result;
}

bool CssParser::tryInterpretLength(const std::string& val, CssLength& out) {
  const std::string v = normalized(val);
  if (v.empty()) {
    out = CssLength{};
    return false;
  }

  size_t unitStart = v.size();
  for (size_t i = 0; i < v.size(); ++i) {
    const char c = v[i];
    if (!std::isdigit(c) && c != '.' && c != '-' && c != '+') {
      unitStart = i;
      break;
    }
  }

  const std::string numPart = v.substr(0, unitStart);
  const std::string unitPart = v.substr(unitStart);

  char* endPtr = nullptr;
  const float numericValue = std::strtof(numPart.c_str(), &endPtr);
  if (endPtr == numPart.c_str()) {
    out = CssLength{};
    return false;  // No number parsed (e.g. auto, inherit, initial)
  }

  auto unit = CssUnit::Pixels;
  if (unitPart == "em") {
    unit = CssUnit::Em;
  } else if (unitPart == "rem") {
    unit = CssUnit::Rem;
  } else if (unitPart == "pt") {
    unit = CssUnit::Points;
  } else if (unitPart == "%") {
    unit = CssUnit::Percent;
  }

  out = CssLength{numericValue, unit};
  return true;
}

// Declaration parsing

void CssParser::parseDeclarationIntoStyle(const std::string& decl, CssStyle& style, std::string& propNameBuf,
                                          std::string& propValueBuf) {
  const size_t colonPos = decl.find(':');
  if (colonPos == std::string::npos || colonPos == 0) return;

  normalizedInto(decl.substr(0, colonPos), propNameBuf);
  normalizedInto(decl.substr(colonPos + 1), propValueBuf);

  if (propNameBuf.empty() || propValueBuf.empty()) return;

  // Strip !important from EVERY value, not only display/direction as before. A declaration
  // written "margin-top: 0 !important" otherwise reached tryInterpretLength() with the
  // suffix attached, failed to parse, and left the margin at its inherited value -- which is
  // how container spacing survived with extra paragraph spacing turned off (#3221).
  const std::string_view stripped = stripTrailingImportant(propValueBuf);
  if (stripped.size() != propValueBuf.size()) propValueBuf.resize(stripped.size());
  if (propValueBuf.empty()) return;

  if (propNameBuf == "float") {
    style.floatLeft = propValueBuf.size() == 4 && endsWithIgnoringCase(propValueBuf, "left");
    style.defined.floatLeft = 1;
  } else if (propNameBuf == "text-transform") {
    // An unsupported value is ignored, so an earlier valid declaration stands.
    if (propValueBuf == "uppercase") {
      style.textTransform = CssTextTransform::Uppercase;
    } else if (propValueBuf == "lowercase") {
      style.textTransform = CssTextTransform::Lowercase;
    } else if (propValueBuf == "capitalize") {
      style.textTransform = CssTextTransform::Capitalize;
    } else if (propValueBuf == "none") {
      style.textTransform = CssTextTransform::None;
    }
  } else if (propNameBuf == "font-variant" || propNameBuf == "font-variant-caps") {
    // small-caps and all-small-caps draw lowercase as small capitals; petite caps are close
    // enough. Other font-variant values (ligatures, numerals) have nothing to draw here.
    if (propValueBuf.find("small-caps") != std::string::npos || propValueBuf.find("petite-caps") != std::string::npos) {
      style.fontVariant = CssFontVariant::SmallCaps;
    } else if (propValueBuf == "normal" || propValueBuf == "none") {
      style.fontVariant = CssFontVariant::Normal;
    }
  } else if (propNameBuf == "initial-letter") {
    // initial-letter: <size> [<sink>]; the size is the lines the letter spans.
    const float lines = std::strtof(propValueBuf.c_str(), nullptr);
    style.initialLetter =
        lines >= 1 ? static_cast<uint8_t>(std::min(static_cast<int>(lines + 0.5f), MAX_INITIAL_LETTER)) : 0;
    style.defined.initialLetter = 1;
  } else if (PARSES_FONT_FAMILIES && propNameBuf == "font-family") {
    style.fontFamily = firstFontFamily(propValueBuf);
    style.defined.fontFamily = 1;
  } else if (propNameBuf == "text-align") {
    style.textAlign = interpretAlignment(propValueBuf);
    style.defined.textAlign = 1;
  } else if (propNameBuf == "font-style") {
    style.fontStyle = interpretFontStyle(propValueBuf);
    style.defined.fontStyle = 1;
  } else if (propNameBuf == "font-weight") {
    style.fontWeight = interpretFontWeight(propValueBuf);
    style.defined.fontWeight = 1;
  } else if (propNameBuf == "text-decoration" || propNameBuf == "text-decoration-line") {
    style.textDecoration = interpretDecoration(propValueBuf);
    style.defined.textDecoration = 1;
  } else if (propNameBuf == "text-indent") {
    style.textIndent = interpretLength(propValueBuf);
    style.defined.textIndent = 1;
  } else if (propNameBuf == "margin-top") {
    style.marginTop = interpretLength(propValueBuf);
    style.defined.marginTop = 1;
  } else if (propNameBuf == "margin-bottom") {
    style.marginBottom = interpretLength(propValueBuf);
    style.defined.marginBottom = 1;
  } else if (propNameBuf == "margin-left") {
    style.marginLeft = interpretLength(propValueBuf);
    style.defined.marginLeft = 1;
  } else if (propNameBuf == "margin-right") {
    style.marginRight = interpretLength(propValueBuf);
    style.defined.marginRight = 1;
  } else if (propNameBuf == "margin") {
    const auto values = splitWhitespace(propValueBuf);
    if (!values.empty()) {
      style.marginTop = interpretLength(values[0]);
      style.marginRight = values.size() >= 2 ? interpretLength(values[1]) : style.marginTop;
      style.marginBottom = values.size() >= 3 ? interpretLength(values[2]) : style.marginTop;
      style.marginLeft = values.size() >= 4 ? interpretLength(values[3]) : style.marginRight;
      style.defined.marginTop = style.defined.marginRight = style.defined.marginBottom = style.defined.marginLeft = 1;
    }
  } else if (propNameBuf == "padding-top") {
    style.paddingTop = interpretLength(propValueBuf);
    style.defined.paddingTop = 1;
  } else if (propNameBuf == "padding-bottom") {
    style.paddingBottom = interpretLength(propValueBuf);
    style.defined.paddingBottom = 1;
  } else if (propNameBuf == "padding-left") {
    style.paddingLeft = interpretLength(propValueBuf);
    style.defined.paddingLeft = 1;
  } else if (propNameBuf == "padding-right") {
    style.paddingRight = interpretLength(propValueBuf);
    style.defined.paddingRight = 1;
  } else if (propNameBuf == "padding") {
    const auto values = splitWhitespace(propValueBuf);
    if (!values.empty()) {
      style.paddingTop = interpretLength(values[0]);
      style.paddingRight = values.size() >= 2 ? interpretLength(values[1]) : style.paddingTop;
      style.paddingBottom = values.size() >= 3 ? interpretLength(values[2]) : style.paddingTop;
      style.paddingLeft = values.size() >= 4 ? interpretLength(values[3]) : style.paddingRight;
      style.defined.paddingTop = style.defined.paddingRight = style.defined.paddingBottom = style.defined.paddingLeft =
          1;
    }
  } else if (propNameBuf == "height") {
    CssLength len;
    if (tryInterpretLength(propValueBuf, len)) {
      style.imageHeight = len;
      style.defined.imageHeight = 1;
    }
  } else if (propNameBuf == "width") {
    CssLength len;
    if (tryInterpretLength(propValueBuf, len)) {
      style.imageWidth = len;
      style.defined.imageWidth = 1;
    }
  } else if (propNameBuf == "display") {
    style.display = (propValueBuf == "none") ? CssDisplay::None : CssDisplay::Block;
    style.defined.display = 1;
  } else if (propNameBuf == "direction") {
    if (propValueBuf == "rtl") {
      style.direction = CssTextDirection::Rtl;
      style.defined.direction = 1;
    } else if (propValueBuf == "ltr") {
      style.direction = CssTextDirection::Ltr;
      style.defined.direction = 1;
    }
  } else if (propNameBuf == "vertical-align") {
    const std::string v = normalized(propValueBuf);
    if (v == "super") {
      style.verticalAlign = CssVerticalAlign::Super;
      style.defined.verticalAlign = 1;
    } else if (v == "sub") {
      style.verticalAlign = CssVerticalAlign::Sub;
      style.defined.verticalAlign = 1;
    }
  } else if (propNameBuf == "list-style-type") {
    // propValueBuf is already normalized and !important-stripped (see normalizedInto).
    style.listStyleType = (propValueBuf == "none") ? CssListStyleType::None : CssListStyleType::Disc;
    style.defined.listStyleType = 1;
  } else if (propNameBuf == "font-size") {
    // Keywords as their usual scale against the parent (medium = 1em).
    struct Keyword {
      std::string_view name;
      float em;
    };
    static constexpr Keyword KEYWORDS[] = {
        {"xx-small", 0.6f}, {"x-small", 0.75f}, {"small", 0.89f},   {"medium", 1.0f}, {"large", 1.2f},
        {"x-large", 1.5f},  {"xx-large", 2.0f}, {"smaller", 0.83f}, {"larger", 1.2f},
    };
    bool matched = false;
    for (const Keyword& keyword : KEYWORDS) {
      if (propValueBuf == keyword.name) {
        style.fontSize = CssLength{keyword.em, CssUnit::Em};
        matched = true;
        break;
      }
    }
    CssLength len;
    if (!matched && tryInterpretLength(propValueBuf, len) && len.value > 0.0f) {
      style.fontSize = len;
      matched = true;
    }
    if (matched) style.defined.fontSize = 1;
  } else if (propNameBuf == "background-color" || propNameBuf == "background") {
    style.shaded = interpretShade(propValueBuf);
    style.defined.shaded = 1;
  } else if (propNameBuf.compare(0, 6, "border") == 0) {
    parseBorderDeclaration(propNameBuf, propValueBuf, style);
  } else if (propNameBuf == "page-break-before" || propNameBuf == "break-before" || propNameBuf == "page-break-after" ||
             propNameBuf == "break-after") {
    // Only a forced break is recorded; auto and avoid leave the layout to the reader.
    const bool forced = propValueBuf == "always" || propValueBuf == "page" || propValueBuf == "left" ||
                        propValueBuf == "right" || propValueBuf == "recto" || propValueBuf == "verso";
    if (forced) {
      if (propNameBuf.find("before") != std::string::npos) {
        style.defined.pageBreakBefore = 1;
      } else {
        style.defined.pageBreakAfter = 1;
      }
    }
  }
}

CssStyle CssParser::parseDeclarations(const std::string& declBlock) {
  CssStyle style;
  std::string propNameBuf;
  std::string propValueBuf;

  size_t start = 0;
  for (size_t i = 0; i <= declBlock.size(); ++i) {
    if (i == declBlock.size() || declBlock[i] == ';') {
      if (i > start) {
        const size_t len = i - start;
        std::string decl = declBlock.substr(start, len);
        if (!decl.empty()) {
          parseDeclarationIntoStyle(decl, style, propNameBuf, propValueBuf);
        }
      }
      start = i + 1;
    }
  }

  return style;
}

// Rule processing

void CssParser::processRuleBlockWithStyle(const std::string& selectorGroup, const CssStyle& style) {
  // A prior insert hit the heap floor (see below) — stop storing rules entirely.
  if (cssHeapBail_) {
    return;
  }

  // Skip rules that define no supported property before splitting selectors (upstream #2604).
  // Mirrors the anySet() guard at the insert site; applyOver(emptyStyle) is a no-op, so
  // bailing here changes nothing but avoids the selector-split/normalize churn.
  if (!style.anySet()) {
    return;
  }

  // Check if we've reached the rule limit before processing
  if (rulesBySelector_.size() >= MAX_RULES) {
    LOG_DBG("CSS", "Reached max rules limit (%zu), stopping CSS parsing", MAX_RULES);
    return;
  }

  // Handle comma-separated selectors
  const auto selectors = splitOnChar(selectorGroup, ',');

  for (const auto& sel : selectors) {
    // Validate selector length before processing
    if (sel.size() > MAX_SELECTOR_LENGTH) {
      LOG_DBG("CSS", "Selector too long (%zu > %zu), skipping", sel.size(), MAX_SELECTOR_LENGTH);
      continue;
    }

    // Normalize the selector
    std::string key = normalized(sel);
    if (key.empty()) continue;

    // ::first-letter / ::first-line (or legacy single-colon) rules are stored under their own key.
    CssPseudo pseudo = CssPseudo::None;
    for (const auto& [name, kind] :
         {std::pair{FIRST_LETTER_SUFFIX, CssPseudo::FirstLetter}, std::pair{FIRST_LINE_SUFFIX, CssPseudo::FirstLine}}) {
      for (const std::string_view suffix : {std::string_view(name), std::string_view(name + 1)}) {
        if (pseudo == CssPseudo::None && key.size() > suffix.size() && endsWithIgnoringCase(key, suffix)) {
          key.resize(key.size() - suffix.size());
          pseudo = kind;
        }
      }
    }

    // TODO: Consider adding support for sibling css selectors in the future
    // Ensure no + in selector as we don't support adjacent CSS selectors for now
    if (key.find('+') != std::string_view::npos) {
      continue;
    }

    // TODO: Consider adding support for direct nested css selectors in the future
    // Ensure no > in selector as we don't support nested CSS selectors for now
    if (key.find('>') != std::string_view::npos) {
      continue;
    }

    // TODO: Consider adding support for attribute css selectors in the future
    // Ensure no [ in selector as we don't support attribute CSS selectors for now
    if (key.find('[') != std::string_view::npos) {
      continue;
    }

    // TODO: Consider adding support for pseudo selectors in the future
    // Ensure no : in selector as we don't support pseudo CSS selectors for now
    if (key.find(':') != std::string_view::npos) {
      continue;
    }

    // TODO: Consider adding support for ID css selectors in the future
    // Ensure no # in selector as we don't support ID CSS selectors for now
    if (key.find('#') != std::string_view::npos) {
      continue;
    }

    // TODO: Consider adding support for general sibling combinator selectors in the future
    // Ensure no ~ in selector as we don't support general sibling combinator CSS selectors for now
    if (key.find('~') != std::string_view::npos) {
      continue;
    }

    // TODO: Consider adding support for wildcard css selectors in the future
    // Ensure no * in selector as we don't support wildcard CSS selectors for now
    if (key.find('*') != std::string_view::npos) {
      continue;
    }

    // TODO: Add support for more complex selectors in the future
    // At the moment, we only ever check for `tag`, `tag.class1` or `.class1`
    // If the selector has whitespace in it, then it's either a CSS selector for a descendant element (e.g. `tag1 tag2`)
    // or some other slightly more advanced CSS selector which we don't support yet
    if (key.find(' ') != std::string_view::npos) {
      continue;
    }

    // Skip if this would exceed the rule limit
    if (rulesBySelector_.size() >= MAX_RULES) {
      LOG_DBG("CSS", "Reached max rules limit, stopping selector processing");
      return;
    }
    if (pseudo != CssPseudo::None) {
      key += pseudo == CssPseudo::FirstLetter ? FIRST_LETTER_SUFFIX : FIRST_LINE_SUFFIX;
      pseudoRules_ |= static_cast<uint8_t>(1u << static_cast<uint8_t>(pseudo));
    }

    // Store or merge with existing (vector kept sorted by selector for binary search).
    // Skip rules that set no e-ink-relevant property: resolveStyle only ever
    // applyOver()s a matched rule, and applyOver(emptyStyle) is a no-op, so an
    // absent selector and a present-but-empty one produce identical output.
    // Calibre stylesheets often carry hundreds of class rules that set only
    // color / font-family / text-transform (all unsupported) — storing each
    // wasted ~130 B of heap and could push a CSS-heavy book past the parser's
    // heap floor, leaving the reader stuck on the "out of bounds" screen.
    auto it =
        std::lower_bound(rulesBySelector_.begin(), rulesBySelector_.end(), key,
                         [](const std::pair<std::string, uint16_t>& e, const std::string& k) { return e.first < k; });
    // Both branches below grow the deque (a pool entry and/or a rule node) by at most one small
    // (~0.5 KB) chunk — never the large contiguous block the old flat vector needed. Bail
    // gracefully if the largest free block runs genuinely low, so a pathological stylesheet can't
    // exhaust it (a deque node's bare `new` aborts under -fno-exceptions); the book then renders
    // with partial CSS instead of crashing. Guarding on the largest block (not total free) keeps
    // the check meaningful once the heap is fragmented.
    const size_t largest = heap_caps_get_largest_free_block(MALLOC_CAP_8BIT);
    if (largest < CSS_GROWTH_HEAP_MARGIN) {
      SdDebugLog::log("CSS", "rule-store bail: rules=%u largest=%u free=%u", (unsigned)rulesBySelector_.size(),
                      (unsigned)largest, (unsigned)ESP.getFreeHeap());
      LOG_ERR("CSS", "Low heap, stopping CSS parse at %u rules (largest %u)", (unsigned)rulesBySelector_.size(),
              (unsigned)largest);
      cssHeapBail_ = true;
      return;
    }
    if (it != rulesBySelector_.end() && it->first == key) {
      // Merge onto the existing selector's style. Copy-on-write: never mutate the shared pool
      // entry (other selectors may reference the same index) — merge a copy and re-intern it.
      CssStyle merged = (it->second < stylePool_.size()) ? stylePool_[it->second] : CssStyle{};
      merged.applyOver(style);
      it->second = internStyle(merged);
    } else if (style.anySet()) {
      rulesBySelector_.insert(it, std::make_pair(key, internStyle(style)));
    }
  }
}

// Main parsing entry point

bool CssParser::loadFromStream(HalFile& source, const std::string_view baseDir) {
  if (!source) {
    LOG_ERR("CSS", "Cannot read from invalid file");
    return false;
  }

  size_t totalRead = 0;

  // Use stack-allocated buffers for parsing to avoid heap reallocations
  StackBuffer selector;
  StackBuffer declBuffer;
  // Keep these as std::string since they're passed by reference to parseDeclarationIntoStyle
  std::string propNameBuf;
  std::string propValueBuf;

  bool inComment = false;
  bool maybeSlash = false;
  bool prevStar = false;

  bool inAtRule = false;
  int atDepth = 0;
  // The at-rule's keyword ("font-face", "media", ...) and whether its body is being collected
  // into declBuffer as an @font-face.
  char atKeyword[16];
  size_t atKeywordLen = 0;
  bool atKeywordDone = false;
  bool inFontFace = false;

  int bodyDepth = 0;
  bool skippingRule = false;
  CssStyle currentStyle;

  auto handleChar = [&](const char c) {
    if (inAtRule) {
      if (c == '{') {
        ++atDepth;
        if (PARSES_FONT_FAMILIES && atDepth == 1 && std::string_view(atKeyword, atKeywordLen) == "font-face") {
          inFontFace = true;
          declBuffer.clear();
        }
      } else if (c == '}') {
        if (atDepth > 0) --atDepth;
        if (atDepth == 0) {
          // A full buffer means a truncated rule: its src may be cut, so it is dropped.
          if (inFontFace && declBuffer.size() < StackBuffer::CAPACITY - 1) parseFontFace(declBuffer.str(), baseDir);
          inFontFace = false;
          declBuffer.clear();
          inAtRule = false;
        }
      } else if (c == ';' && atDepth == 0) {
        inAtRule = false;
      } else if (atDepth == 0 && !atKeywordDone) {
        const bool identChar = std::isalnum(static_cast<unsigned char>(c)) || c == '-' || c == '_';
        if (identChar && atKeywordLen < sizeof(atKeyword)) {
          atKeyword[atKeywordLen++] = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
        } else {
          atKeywordDone = true;
        }
      } else if (inFontFace && atDepth == 1) {
        declBuffer.push_back(c);
      }
      return;
    }

    if (bodyDepth == 0) {
      if (selector.empty() && isCssWhitespace(c)) {
        return;
      }
      if (c == '@' && selector.empty()) {
        inAtRule = true;
        atDepth = 0;
        atKeywordLen = 0;
        atKeywordDone = false;
        return;
      }
      if (c == '{') {
        bodyDepth = 1;
        currentStyle = CssStyle{};
        declBuffer.clear();
        if (selector.size() > MAX_SELECTOR_LENGTH * 4) {
          skippingRule = true;
        }
        return;
      }
      selector.push_back(c);
      return;
    }

    // bodyDepth > 0
    if (c == '{') {
      ++bodyDepth;
      return;
    }
    if (c == '}') {
      --bodyDepth;
      if (bodyDepth == 0) {
        if (!skippingRule && !declBuffer.empty()) {
          parseDeclarationIntoStyle(declBuffer.str(), currentStyle, propNameBuf, propValueBuf);
        }
        if (!skippingRule) {
          processRuleBlockWithStyle(selector.str(), currentStyle);
        }
        selector.clear();
        declBuffer.clear();
        skippingRule = false;
        return;
      }
      return;
    }
    if (bodyDepth > 1) {
      return;
    }
    if (!skippingRule) {
      if (c == ';') {
        if (!declBuffer.empty()) {
          parseDeclarationIntoStyle(declBuffer.str(), currentStyle, propNameBuf, propValueBuf);
          declBuffer.clear();
        }
      } else {
        declBuffer.push_back(c);
      }
    }
  };

  char buffer[READ_BUFFER_SIZE];
  while (source.available()) {
    int bytesRead = source.read(buffer, sizeof(buffer));
    if (bytesRead <= 0) break;

    totalRead += static_cast<size_t>(bytesRead);

    for (int i = 0; i < bytesRead; ++i) {
      const char c = buffer[i];

      if (inComment) {
        if (prevStar && c == '/') {
          inComment = false;
          prevStar = false;
          continue;
        }
        prevStar = c == '*';
        continue;
      }

      if (maybeSlash) {
        if (c == '*') {
          inComment = true;
          maybeSlash = false;
          prevStar = false;
          continue;
        }
        handleChar('/');
        maybeSlash = false;
        // fall through to process current char
      }

      if (c == '/') {
        maybeSlash = true;
        continue;
      }

      handleChar(c);
    }
  }

  if (maybeSlash) {
    handleChar('/');
  }

  LOG_DBG("CSS", "Parsed %zu rules from %zu bytes", rulesBySelector_.size(), totalRead);
  return true;
}

// Style resolution

uint16_t CssParser::internStyle(const CssStyle& style) {
  for (size_t i = 0; i < stylePool_.size(); ++i) {
    if (stylePool_[i] == style) return static_cast<uint16_t>(i);
  }
  stylePool_.push_back(style);
  return static_cast<uint16_t>(stylePool_.size() - 1);
}

const CssStyle* CssParser::findRule(const std::string& key) const {
  const auto it =
      std::lower_bound(rulesBySelector_.begin(), rulesBySelector_.end(), key,
                       [](const std::pair<std::string, uint16_t>& e, const std::string& k) { return e.first < k; });
  if (it != rulesBySelector_.end() && it->first == key && it->second < stylePool_.size()) {
    return &stylePool_[it->second];
  }
  return nullptr;
}

CssStyle CssParser::resolveStyle(const std::string& tagName, const std::string& classAttr,
                                 const CssPseudo pseudo) const {
  if (pseudo != CssPseudo::None && !hasPseudoRules(pseudo)) return CssStyle{};
  const uint32_t freeHeap = ESP.getFreeHeap();
  if (freeHeap < MIN_FREE_HEAP_FOR_CSS) {
    // Latched per load, not per boot: this is the one bail that silently unstyles a whole
    // chapter AND caches the result, so it has to be visible on every build it happens on --
    // and on the SD log, since the X3 has no serial and LOG_DBG alone left it undiagnosable.
    if (!styleGateBail_) {
      styleGateBail_ = true;
      SdDebugLog::log("CSS", "style gate bail: free=%u < %u largest=%u - chapter lays out unstyled", freeHeap,
                      (unsigned)MIN_FREE_HEAP_FOR_CSS, (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_8BIT));
      LOG_ERR("CSS", "Low heap (%u B) below MIN_FREE_HEAP_FOR_CSS (%u) - returning empty style", freeHeap,
              static_cast<unsigned>(MIN_FREE_HEAP_FOR_CSS));
    }
    return CssStyle{};
  }
  CssStyle result;
  const std::string tag = normalized(tagName);
  const char* const suffix = pseudo == CssPseudo::FirstLetter ? FIRST_LETTER_SUFFIX
                             : pseudo == CssPseudo::FirstLine ? FIRST_LINE_SUFFIX
                                                              : "";

  // 1. Apply element-level style (lowest priority)
  if (const CssStyle* tagStyle = findRule(tag + suffix)) {
    result.applyOver(*tagStyle);
  }

  // TODO: Support combinations of classes (e.g. style on .class1.class2)
  // 2. Apply class styles (medium priority)
  if (!classAttr.empty()) {
    const auto classes = splitWhitespace(classAttr);

    for (const auto& cls : classes) {
      std::string classKey = "." + normalized(cls) + suffix;
      if (const CssStyle* classStyle = findRule(classKey)) {
        result.applyOver(*classStyle);
      }
    }

    // TODO: Support combinations of classes (e.g. style on p.class1.class2)
    // 3. Apply element.class styles (higher priority)
    for (const auto& cls : classes) {
      std::string combinedKey = tag + "." + normalized(cls) + suffix;
      if (const CssStyle* combinedStyle = findRule(combinedKey)) {
        result.applyOver(*combinedStyle);
      }
    }
  }

  return result;
}

// Chapter selector set

namespace {
constexpr uint32_t FNV_OFFSET = 2166136261u;

uint32_t fnvStep(const uint32_t h, const char c) {
  return (h ^ static_cast<uint8_t>(std::tolower(static_cast<unsigned char>(c)))) * 16777619u;
}

uint32_t fnvHash(const char* s, const size_t len) {
  uint32_t h = FNV_OFFSET;
  for (size_t i = 0; i < len; ++i) h = fnvStep(h, s[i]);
  return h;
}

bool isXmlSpace(const char c) { return c == ' ' || c == '\t' || c == '\n' || c == '\r'; }

// Heap, not stack: the scan runs inside a section build whose stack is already deep.
constexpr size_t SCAN_BUFFER_SIZE = 1024;
}  // namespace

bool CssParser::SelectorSet::insert(const uint32_t hash) {
  uint32_t* const begin = hashes_.get();
  uint32_t* const end = begin + count_;
  uint32_t* const it = std::lower_bound(begin, end, hash);
  if (it != end && *it == hash) return true;
  if (count_ >= CAPACITY) return false;
  memmove(it + 1, it, static_cast<size_t>(end - it) * sizeof(uint32_t));
  *it = hash;
  ++count_;
  return true;
}

bool CssParser::SelectorSet::contains(const uint32_t hash) const {
  const uint32_t* const begin = hashes_.get();
  return std::binary_search(begin, begin + count_, hash);
}

bool CssParser::SelectorSet::wants(const std::string& storedKey) const {
  if (!hashes_) return true;
  // A ::first-letter or ::first-line rule matches where its element does.
  const size_t colon = storedKey.find(':');
  const std::string_view key = std::string_view(storedKey).substr(0, colon);
  const size_t dot = key.find('.');
  if (dot == std::string::npos) return contains(fnvHash(key.data(), key.size()));
  if (!contains(fnvHash(key.data() + dot, key.size() - dot))) return false;
  return dot == 0 || contains(fnvHash(key.data(), dot));
}

bool CssParser::SelectorSet::scan(HalFile& html) {
  count_ = 0;
  hashes_ = makeUniqueNoThrow<uint32_t[]>(CAPACITY);
  const auto buf = makeUniqueNoThrow<char[]>(SCAN_BUFFER_SIZE);
  if (!hashes_ || !buf) {
    LOG_ERR("CSS", "OOM: chapter selector scan");
    hashes_.reset();
    return false;
  }

  // A tolerant tag/attribute tokenizer, not an XML parser: it only has to find every element
  // name and class token expat will report. Extra names (from comments, say) just keep a rule.
  enum class State : uint8_t { Text, Open, TagName, InTag, AttrName, AfterAttrName, BeforeValue, Value, Skip };
  static constexpr char CLASS_ATTR[] = "class";
  State state = State::Text;
  uint32_t h = 0;
  char quote = 0;
  int classMatch = 0;  // chars of CLASS_ATTR matched so far; -1 once the name diverges
  bool isClass = false;
  bool inToken = false;
  bool ok = true;

  const auto startAttrName = [&](const char c) {
    classMatch = c == CLASS_ATTR[0] ? 1 : -1;
    state = State::AttrName;
  };

  int n;
  while (ok && (n = static_cast<int>(html.read(buf.get(), SCAN_BUFFER_SIZE))) > 0) {
    for (int i = 0; i < n && ok; ++i) {
      const char c = buf[i];
      switch (state) {
        case State::Text:
          if (c == '<') state = State::Open;
          break;
        case State::Open:
          if (std::isalpha(static_cast<unsigned char>(c)) || c == '_' || c == ':') {
            h = fnvStep(FNV_OFFSET, c);
            state = State::TagName;
          } else {
            state = c == '>' ? State::Text : State::Skip;  // end tag, comment, <!DOCTYPE>, <?xml?>
          }
          break;
        case State::TagName:
          if (!isXmlSpace(c) && c != '>' && c != '/') {
            h = fnvStep(h, c);
            break;
          }
          ok = insert(h);
          state = c == '>' ? State::Text : State::InTag;
          break;
        case State::InTag:
          if (c == '>') {
            state = State::Text;
          } else if (c == '"' || c == '\'') {
            quote = c;  // stray value: skip it so a '>' inside cannot end the tag
            isClass = false;
            state = State::Value;
          } else if (!isXmlSpace(c) && c != '/') {
            startAttrName(c);
          }
          break;
        case State::AttrName:
          if (c == '=' || c == '>' || c == '/' || isXmlSpace(c)) {
            isClass = classMatch == static_cast<int>(sizeof(CLASS_ATTR) - 1);
            state = c == '=' ? State::BeforeValue : c == '>' ? State::Text : State::AfterAttrName;
          } else if (classMatch >= 0) {
            classMatch = (static_cast<size_t>(classMatch) < sizeof(CLASS_ATTR) - 1 && c == CLASS_ATTR[classMatch])
                             ? classMatch + 1
                             : -1;
          }
          break;
        case State::AfterAttrName:
          if (c == '=') {
            state = State::BeforeValue;
          } else if (c == '>') {
            state = State::Text;
          } else if (!isXmlSpace(c) && c != '/') {
            startAttrName(c);
          }
          break;
        case State::BeforeValue:
          if (c == '"' || c == '\'') {
            quote = c;
            inToken = false;
            state = State::Value;
          } else if (c == '>') {
            state = State::Text;
          } else if (!isXmlSpace(c)) {
            state = State::InTag;  // unquoted value: not XML; skip it
          }
          break;
        case State::Value:
          if (c == quote) {
            if (isClass && inToken) ok = insert(h);
            inToken = false;
            state = State::InTag;
          } else if (isClass) {
            if (isXmlSpace(c)) {
              if (inToken) ok = insert(h);
              inToken = false;
            } else {
              if (!inToken) h = fnvStep(FNV_OFFSET, '.');
              h = fnvStep(h, c);
              inToken = true;
            }
          }
          break;
        case State::Skip:
          if (c == '>') state = State::Text;
          break;
      }
    }
  }
  if (!ok || html.available() > 0) {
    LOG_DBG("CSS", "Chapter selector scan unusable (%s) - loading every rule", ok ? "read error" : "too many names");
    hashes_.reset();
    count_ = 0;
    return false;
  }
  return true;
}

// Inline style parsing (static - doesn't need rule database)

CssStyle CssParser::parseInlineStyle(const std::string& styleValue) { return parseDeclarations(styleValue); }

// Cache serialization

// Cache file name (version is CssParser::CSS_CACHE_VERSION)
constexpr char rulesCache[] = "/css_rules.cache";
constexpr char fontFacesCache[] = "/css_fonts.cache";

bool CssParser::hasCache() const { return Storage.exists((cachePath + rulesCache).c_str()); }

void CssParser::deleteCache() const {
  if (hasCache()) Storage.remove((cachePath + rulesCache).c_str());
  if (Storage.exists((cachePath + fontFacesCache).c_str())) Storage.remove((cachePath + fontFacesCache).c_str());
}

void CssParser::parseFontFace(const std::string& declBlock, const std::string_view baseDir) {
  CssFontFace face;
  std::string src;
  std::string name;
  std::string value;
  // Split on ';' outside quotes and parentheses: a data: URL holds one, and src paths keep their case.
  std::vector<std::string> decls;
  {
    size_t start = 0;
    int parens = 0;
    char quote = 0;
    for (size_t i = 0; i <= declBlock.size(); ++i) {
      const char c = i < declBlock.size() ? declBlock[i] : ';';
      if (quote) {
        if (c == quote) quote = 0;
      } else if (c == '"' || c == '\'') {
        quote = c;
      } else if (c == '(') {
        ++parens;
      } else if (c == ')' && parens > 0) {
        --parens;
      } else if (c == ';' && parens == 0) {
        if (i > start) decls.push_back(declBlock.substr(start, i - start));
        start = i + 1;
      }
    }
  }
  for (const std::string& decl : decls) {
    const size_t colon = decl.find(':');
    if (colon == std::string::npos) continue;
    normalizedInto(decl.substr(0, colon), name);
    if (name == "font-family") {
      normalizedInto(decl.substr(colon + 1), value);
      const std::string_view family = unquoteCss(value);
      if (!family.empty()) face.family = hashFontFamily(family);
    } else if (name == "font-weight") {
      normalizedInto(decl.substr(colon + 1), value);
      face.bold = interpretFontWeight(value) == CssFontWeight::Bold;
    } else if (name == "font-style") {
      normalizedInto(decl.substr(colon + 1), value);
      face.italic = value != "normal";
    } else if (name == "src") {
      src = decl.substr(colon + 1);  // paths are case-sensitive: not normalized
    }
  }
  if (face.family == 0) return;

  // The first url() FreeType reads without gzip: .woff/.woff2 and .svg files are skipped.
  const std::string_view srcView(src);
  for (size_t pos = 0; (pos = srcView.find("url(", pos)) != std::string_view::npos;) {
    const size_t close = srcView.find(')', pos);
    if (close == std::string_view::npos) break;
    const std::string_view url = unquoteCss(srcView.substr(pos + 4, close - pos - 4));
    const bool skipped = url.empty() || url.substr(0, 5) == "data:" || endsWithIgnoringCase(url, ".woff") ||
                         endsWithIgnoringCase(url, ".woff2") || endsWithIgnoringCase(url, ".svg");
    if (!skipped) {
      if (baseDir.size() + url.size() > MAX_FONT_FACE_HREF) {
        LOG_ERR("CSS", "Ignoring @font-face with long src (%zu bytes)", baseDir.size() + url.size());
        return;
      }
      if (fontFaces_.size() >= MAX_FONT_FACES) {
        LOG_ERR("CSS", "Ignoring @font-face past %zu faces", MAX_FONT_FACES);
        return;
      }
      if (fontFaces_.empty()) fontFaces_.reserve(8);
      face.href.reserve(baseDir.size() + url.size());
      face.href.assign(baseDir.data(), baseDir.size());
      face.href.append(url.data(), url.size());
      fontFaces_.push_back(std::move(face));
      return;
    }
    pos = close;
  }
}

void CssParser::dropUnembeddedFamilies() {
  const auto embedded = [this](const uint32_t family) {
    return std::any_of(fontFaces_.begin(), fontFaces_.end(),
                       [family](const CssFontFace& face) { return face.family == family; });
  };
  // With embedded fonts, another named family is the reader font again (0, still defined); without,
  // no family selects anything and the property goes.
  const bool anyFaces = !fontFaces_.empty();
  bool anyEmptied = false;
  for (CssStyle& style : stylePool_) {
    if (!style.defined.fontFamily) continue;
    if (anyFaces && (style.fontFamily == 0 || embedded(style.fontFamily))) continue;
    style.fontFamily = 0;
    if (anyFaces) continue;
    style.defined.fontFamily = 0;
    anyEmptied = anyEmptied || !style.anySet();
  }
  if (!anyEmptied) return;
  // Pool entries stay (indices are shared); only selectors pointing at an emptied style go.
  rulesBySelector_.erase(std::remove_if(rulesBySelector_.begin(), rulesBySelector_.end(),
                                        [this](const std::pair<std::string, uint16_t>& rule) {
                                          return rule.second < stylePool_.size() && !stylePool_[rule.second].anySet();
                                        }),
                         rulesBySelector_.end());
}

// Layout: version, face count, then per face: family hash, flags (bit 0 bold, bit 1 italic),
// href length, href bytes.
bool CssParser::saveFontFaces() const {
  if (cachePath.empty()) return false;
  const std::string path = cachePath + fontFacesCache;
  if (Storage.exists(path.c_str())) Storage.remove(path.c_str());
  if (fontFaces_.empty()) return true;

  HalFile file;
  if (!Storage.openFileForWrite("CSS", path, file)) return false;
  bool ok = true;
  const auto put = [&file, &ok](const void* data, const size_t size) {
    ok = ok && file.write(static_cast<const uint8_t*>(data), size) == size;
  };
  const uint8_t header[] = {CSS_CACHE_VERSION, static_cast<uint8_t>(fontFaces_.size())};
  put(header, sizeof(header));
  for (const CssFontFace& face : fontFaces_) {
    const uint8_t flags = (face.bold ? 1 : 0) | (face.italic ? 2 : 0);
    const auto len = static_cast<uint8_t>(std::min(face.href.size(), MAX_FONT_FACE_HREF));
    put(&face.family, sizeof(face.family));
    put(&flags, sizeof(flags));
    put(&len, sizeof(len));
    put(face.href.data(), len);
  }
  if (!ok || !file.close()) {
    LOG_ERR("CSS", "Failed to write font faces");
    file.close();
    Storage.remove(path.c_str());
    return false;
  }
  return true;
}

bool CssParser::loadFontFaces(const std::string& cachePath, std::vector<CssFontFace>& out) {
  out.clear();
  HalFile file;
  if (!Storage.exists((cachePath + fontFacesCache).c_str()) ||
      !Storage.openFileForRead("CSS", cachePath + fontFacesCache, file)) {
    return false;
  }
  uint8_t header[2];
  if (file.read(header, sizeof(header)) != sizeof(header) || header[0] != CSS_CACHE_VERSION ||
      header[1] > MAX_FONT_FACES) {
    return false;
  }
  out.reserve(header[1]);
  for (uint8_t i = 0; i < header[1]; ++i) {
    CssFontFace face;
    uint8_t flags = 0;
    uint8_t len = 0;
    if (file.read(&face.family, sizeof(face.family)) != sizeof(face.family) ||
        file.read(&flags, sizeof(flags)) != sizeof(flags) || file.read(&len, sizeof(len)) != sizeof(len)) {
      out.clear();
      return false;
    }
    face.bold = (flags & 1) != 0;
    face.italic = (flags & 2) != 0;
    face.href.resize(len);
    if (file.read(face.href.data(), len) != len) {
      out.clear();
      return false;
    }
    out.push_back(std::move(face));
  }
  return true;
}

bool CssParser::saveToCache() const {
  if (cachePath.empty()) {
    return false;
  }

  HalFile file;
  if (!Storage.openFileForWrite("CSS", cachePath + rulesCache, file)) {
    return false;
  }

  // Write version
  file.write(CssParser::CSS_CACHE_VERSION);

  // Write rule count
  const auto ruleCount = static_cast<uint16_t>(rulesBySelector_.size());
  file.write(reinterpret_cast<const uint8_t*>(&ruleCount), sizeof(ruleCount));

  // Write each rule: selector string + CssStyle fields
  for (const auto& pair : rulesBySelector_) {
    if (pair.second >= stylePool_.size()) continue;  // defensive: skip a dangling index
    // Write selector string (length-prefixed)
    const auto selectorLen = static_cast<uint16_t>(pair.first.size());
    file.write(reinterpret_cast<const uint8_t*>(&selectorLen), sizeof(selectorLen));
    file.write(reinterpret_cast<const uint8_t*>(pair.first.data()), selectorLen);

    // Write CssStyle fields (all are POD types). Styles are pooled in RAM (dedup); the on-disk
    // format stays flat — one full style per selector — so the cache version is unchanged.
    const CssStyle& style = stylePool_[pair.second];
    file.write(static_cast<uint8_t>(style.textAlign));
    file.write(static_cast<uint8_t>(style.fontStyle));
    file.write(static_cast<uint8_t>(style.fontWeight));
    file.write(static_cast<uint8_t>(style.textDecoration));
    file.write(static_cast<uint8_t>(style.direction));

    // Write CssLength fields (value + unit)
    auto writeLength = [&file](const CssLength& len) {
      file.write(reinterpret_cast<const uint8_t*>(&len.value), sizeof(len.value));
      file.write(static_cast<uint8_t>(len.unit));
    };

    writeLength(style.textIndent);
    writeLength(style.marginTop);
    writeLength(style.marginBottom);
    writeLength(style.marginLeft);
    writeLength(style.marginRight);
    writeLength(style.paddingTop);
    writeLength(style.paddingBottom);
    writeLength(style.paddingLeft);
    writeLength(style.paddingRight);
    writeLength(style.imageHeight);
    writeLength(style.imageWidth);
    file.write(static_cast<uint8_t>(style.display));
    file.write(static_cast<uint8_t>(style.verticalAlign));
    file.write(static_cast<uint8_t>(style.listStyleType));

    // Write defined flags as uint32_t
    uint32_t definedBits = 0;
    if (style.defined.textAlign) definedBits |= 1 << 0;
    if (style.defined.fontStyle) definedBits |= 1 << 1;
    if (style.defined.fontWeight) definedBits |= 1 << 2;
    if (style.defined.textDecoration) definedBits |= 1 << 3;
    if (style.defined.textIndent) definedBits |= 1 << 4;
    if (style.defined.marginTop) definedBits |= 1 << 5;
    if (style.defined.marginBottom) definedBits |= 1 << 6;
    if (style.defined.marginLeft) definedBits |= 1 << 7;
    if (style.defined.marginRight) definedBits |= 1 << 8;
    if (style.defined.paddingTop) definedBits |= 1 << 9;
    if (style.defined.paddingBottom) definedBits |= 1 << 10;
    if (style.defined.paddingLeft) definedBits |= 1 << 11;
    if (style.defined.paddingRight) definedBits |= 1 << 12;
    if (style.defined.imageHeight) definedBits |= 1 << 13;
    if (style.defined.imageWidth) definedBits |= 1 << 14;
    if (style.defined.display) definedBits |= 1 << 15;
    if (style.defined.direction) definedBits |= 1 << 16;
    if (style.defined.verticalAlign) definedBits |= 1 << 17;
    if (style.defined.listStyleType) definedBits |= 1 << 18;
    if (style.defined.pageBreakBefore) definedBits |= 1 << 19;
    if (style.defined.pageBreakAfter) definedBits |= 1 << 20;
    if (style.defined.borderTop) definedBits |= 1 << 21;
    if (style.defined.borderRight) definedBits |= 1 << 22;
    if (style.defined.borderBottom) definedBits |= 1 << 23;
    if (style.defined.borderLeft) definedBits |= 1 << 24;
    if (style.defined.shaded) definedBits |= 1 << 25;
    if (style.defined.fontSize) definedBits |= 1 << 26;
    if (style.defined.fontFamily) definedBits |= 1 << 27;
    if (style.defined.floatLeft) definedBits |= 1 << 28;
    if (style.defined.initialLetter) definedBits |= 1 << 29;
    file.write(reinterpret_cast<const uint8_t*>(&definedBits), sizeof(definedBits));

    // Borders: width + style per side (top, right, bottom, left), the declared-part masks, shade.
    uint8_t border[BORDER_RECORD_BYTES];
    size_t at = 0;
    for (const CssBorderSide* side : {&style.borderTop, &style.borderRight, &style.borderBottom, &style.borderLeft}) {
      border[at++] = side->width;
      border[at++] = static_cast<uint8_t>(side->style);
    }
    border[at++] = static_cast<uint8_t>(style.borderWidthsDefined | (style.borderStylesDefined << 4));
    border[at++] = style.shaded ? 1 : 0;
    file.write(border, sizeof(border));
    writeLength(style.fontSize);
    file.write(reinterpret_cast<const uint8_t*>(&style.fontFamily), sizeof(style.fontFamily));
    const uint8_t dropCap[2] = {static_cast<uint8_t>(style.floatLeft ? 1 : 0), style.initialLetter};
    file.write(dropCap, sizeof(dropCap));
    file.write(static_cast<uint8_t>(style.textTransform));
    file.write(static_cast<uint8_t>(style.fontVariant));
  }

  LOG_DBG("CSS", "Saved %u rules to cache", ruleCount);
  return true;
}

bool CssParser::loadFromCache(const SelectorSet* only) {
  if (cachePath.empty()) {
    return false;
  }

  HalFile file;
  if (!Storage.openFileForRead("CSS", cachePath + rulesCache, file)) {
    return false;
  }

  // Clear existing rules
  clear();

  // Read and verify version
  uint8_t version = 0;
  if (file.read(&version, 1) != 1 || version != CssParser::CSS_CACHE_VERSION) {
    LOG_DBG("CSS", "Cache version mismatch (got %u, expected %u), removing stale cache for rebuild", version,
            CssParser::CSS_CACHE_VERSION);
    // Explicitly close() file before calling Storage.remove()
    file.close();
    Storage.remove((cachePath + rulesCache).c_str());
    return false;
  }

  // Read rule count
  uint16_t ruleCount = 0;
  if (file.read(&ruleCount, sizeof(ruleCount)) != sizeof(ruleCount)) {
    return false;
  }

  if (ruleCount > MAX_RULES) {
    LOG_DBG("CSS", "Invalid cache rule count (%u > %zu)", ruleCount, MAX_RULES);
    rulesBySelector_.clear();
    return false;
  }

  // rulesBySelector_ is a std::deque (chunked storage); no reserve() and, deliberately, no single
  // contiguous block for all rules — that block was the heap-fragmentation source this container
  // change fixes. emplace_back below grows it one small chunk at a time.

  auto hasRemainingBytes = [&file](const size_t neededBytes) -> bool {
    return static_cast<size_t>(file.available()) >= neededBytes;
  };

  constexpr size_t CSS_LENGTH_FIELD_COUNT = 11;
  constexpr size_t CSS_LENGTH_BYTES = sizeof(float) + sizeof(uint8_t);
  constexpr size_t CSS_FIXED_STYLE_BYTES =
      5 * sizeof(uint8_t) + (CSS_LENGTH_FIELD_COUNT * CSS_LENGTH_BYTES) + sizeof(uint8_t) + sizeof(uint32_t);

  // Free heap when the load started; the budget below is measured against it (see
  // CSS_CACHE_BYTE_BUDGET). Sampled after clear() so the outgoing stylesheet's memory is already
  // back in the pool and does not count as this load's consumption.
  const uint32_t freeAtStart = ESP.getFreeHeap();

  // Read each rule
  for (uint16_t i = 0; i < ruleCount; ++i) {
    // Two independent stop conditions. Bail keeps the rules loaded so far -- partial CSS renders
    // fine, and unlike the old absolute-reserve gate this can no longer stop at zero rules.
    const uint32_t freeNow = ESP.getFreeHeap();
    const size_t largest = heap_caps_get_largest_free_block(MALLOC_CAP_8BIT);
    const uint32_t consumed = (freeAtStart > freeNow) ? (freeAtStart - freeNow) : 0;

    // 1. Hard safety floor, from rule 0. Purely to stop before a deque node's bare `new` aborts
    //    under -fno-exceptions -- not a layout reserve. Same floor the stream path uses.
    // 2. Consumption budget, once the minimum tranche is in.
    const bool hardFloor = largest < CSS_GROWTH_HEAP_MARGIN;
    const bool overBudget = i >= CSS_MIN_RULES && consumed >= CSS_CACHE_BYTE_BUDGET;
    if (hardFloor || overBudget) {
      SdDebugLog::log("CSS", "cache-load bail (%s): rules=%u/%u consumed=%u/%u free=%u largest=%u",
                      hardFloor ? "floor" : "budget", (unsigned)rulesBySelector_.size(), (unsigned)ruleCount,
                      (unsigned)consumed, (unsigned)CSS_CACHE_BYTE_BUDGET, (unsigned)freeNow, (unsigned)largest);
      LOG_ERR("CSS", "Stopping cache load at %u/%u rules (%s, consumed %u B)", (unsigned)rulesBySelector_.size(),
              (unsigned)ruleCount, hardFloor ? "heap floor" : "budget", (unsigned)consumed);
      cssHeapBail_ = true;
      break;
    }

    // Read selector string
    uint16_t selectorLen = 0;
    if (!hasRemainingBytes(sizeof(selectorLen))) {
      rulesBySelector_.clear();
      return false;
    }
    if (file.read(&selectorLen, sizeof(selectorLen)) != sizeof(selectorLen)) {
      rulesBySelector_.clear();
      return false;
    }

    if (selectorLen == 0 || selectorLen > MAX_SELECTOR_LENGTH || !hasRemainingBytes(selectorLen)) {
      LOG_DBG("CSS", "Invalid selector length in cache: %u", selectorLen);
      rulesBySelector_.clear();
      return false;
    }

    std::string selector;
    selector.resize(selectorLen);
    if (file.read(&selector[0], selectorLen) != selectorLen) {
      rulesBySelector_.clear();
      return false;
    }

    if (!hasRemainingBytes(CSS_FIXED_STYLE_BYTES)) {
      LOG_DBG("CSS", "Truncated CSS cache while reading style payload");
      rulesBySelector_.clear();
      return false;
    }

    // Read CssStyle fields
    CssStyle style;
    uint8_t enumVal;

    if (file.read(&enumVal, 1) != 1) {
      rulesBySelector_.clear();
      return false;
    }
    style.textAlign = static_cast<CssTextAlign>(enumVal);

    if (file.read(&enumVal, 1) != 1) {
      rulesBySelector_.clear();
      return false;
    }
    style.fontStyle = static_cast<CssFontStyle>(enumVal);

    if (file.read(&enumVal, 1) != 1) {
      rulesBySelector_.clear();
      return false;
    }
    style.fontWeight = static_cast<CssFontWeight>(enumVal);

    if (file.read(&enumVal, 1) != 1) {
      rulesBySelector_.clear();
      return false;
    }
    style.textDecoration = static_cast<CssTextDecoration>(enumVal & CSS_TEXT_DECORATION_MASK);

    if (file.read(&enumVal, 1) != 1) {
      rulesBySelector_.clear();
      return false;
    }
    style.direction = static_cast<CssTextDirection>(enumVal);

    // Read CssLength fields
    auto readLength = [&file](CssLength& len) -> bool {
      if (file.read(&len.value, sizeof(len.value)) != sizeof(len.value)) {
        return false;
      }
      uint8_t unitVal;
      if (file.read(&unitVal, 1) != 1) {
        return false;
      }
      len.unit = static_cast<CssUnit>(unitVal);
      return true;
    };

    if (!readLength(style.textIndent) || !readLength(style.marginTop) || !readLength(style.marginBottom) ||
        !readLength(style.marginLeft) || !readLength(style.marginRight) || !readLength(style.paddingTop) ||
        !readLength(style.paddingBottom) || !readLength(style.paddingLeft) || !readLength(style.paddingRight) ||
        !readLength(style.imageHeight) || !readLength(style.imageWidth)) {
      rulesBySelector_.clear();
      return false;
    }

    // Read display value
    uint8_t displayVal;
    if (file.read(&displayVal, 1) != 1) {
      rulesBySelector_.clear();
      return false;
    }
    style.display = static_cast<CssDisplay>(displayVal);

    // Read verticalAlign value
    uint8_t verticalAlignVal;
    if (file.read(&verticalAlignVal, 1) != 1) {
      rulesBySelector_.clear();
      return false;
    }
    style.verticalAlign = static_cast<CssVerticalAlign>(verticalAlignVal);

    // Read listStyleType value
    uint8_t listStyleTypeVal;
    if (file.read(&listStyleTypeVal, 1) != 1) {
      rulesBySelector_.clear();
      return false;
    }
    style.listStyleType = static_cast<CssListStyleType>(listStyleTypeVal);

    // Read defined flags
    uint32_t definedBits = 0;
    if (file.read(&definedBits, sizeof(definedBits)) != sizeof(definedBits)) {
      rulesBySelector_.clear();
      return false;
    }
    style.defined.textAlign = (definedBits & 1 << 0) != 0;
    style.defined.fontStyle = (definedBits & 1 << 1) != 0;
    style.defined.fontWeight = (definedBits & 1 << 2) != 0;
    style.defined.textDecoration = (definedBits & 1 << 3) != 0;
    style.defined.textIndent = (definedBits & 1 << 4) != 0;
    style.defined.marginTop = (definedBits & 1 << 5) != 0;
    style.defined.marginBottom = (definedBits & 1 << 6) != 0;
    style.defined.marginLeft = (definedBits & 1 << 7) != 0;
    style.defined.marginRight = (definedBits & 1 << 8) != 0;
    style.defined.paddingTop = (definedBits & 1 << 9) != 0;
    style.defined.paddingBottom = (definedBits & 1 << 10) != 0;
    style.defined.paddingLeft = (definedBits & 1 << 11) != 0;
    style.defined.paddingRight = (definedBits & 1 << 12) != 0;
    style.defined.imageHeight = (definedBits & 1 << 13) != 0;
    style.defined.imageWidth = (definedBits & 1 << 14) != 0;
    style.defined.display = (definedBits & 1 << 15) != 0;
    style.defined.direction = (definedBits & 1 << 16) != 0;
    style.defined.verticalAlign = (definedBits & 1 << 17) != 0;
    style.defined.listStyleType = (definedBits & 1 << 18) != 0;
    style.defined.pageBreakBefore = (definedBits & 1 << 19) != 0;
    style.defined.pageBreakAfter = (definedBits & 1 << 20) != 0;
    style.defined.borderTop = (definedBits & 1 << 21) != 0;
    style.defined.borderRight = (definedBits & 1 << 22) != 0;
    style.defined.borderBottom = (definedBits & 1 << 23) != 0;
    style.defined.borderLeft = (definedBits & 1 << 24) != 0;
    style.defined.shaded = (definedBits & 1 << 25) != 0;
    style.defined.fontSize = (definedBits & 1 << 26) != 0;
    style.defined.fontFamily = (definedBits & 1 << 27) != 0;
    style.defined.floatLeft = (definedBits & 1 << 28) != 0;
    style.defined.initialLetter = (definedBits & 1 << 29) != 0;

    uint8_t border[BORDER_RECORD_BYTES];
    if (file.read(border, sizeof(border)) != sizeof(border)) {
      rulesBySelector_.clear();
      return false;
    }
    {
      size_t at = 0;
      bool borderOk = true;
      for (CssBorderSide* side : {&style.borderTop, &style.borderRight, &style.borderBottom, &style.borderLeft}) {
        side->width = border[at++];
        const uint8_t borderStyle = border[at++];
        if (borderStyle > static_cast<uint8_t>(CssBorderStyle::Dashed)) borderOk = false;
        side->style = static_cast<CssBorderStyle>(borderStyle);
      }
      style.borderWidthsDefined = border[at] & 0x0f;
      style.borderStylesDefined = border[at++] >> 4;
      if (border[at] > 1 || !borderOk) {
        rulesBySelector_.clear();
        return false;
      }
      style.shaded = border[at] != 0;
    }
    {
      uint8_t unit = 0;
      if (file.read(&style.fontSize.value, sizeof(float)) != sizeof(float) || file.read(&unit, 1) != 1 ||
          unit > static_cast<uint8_t>(CssUnit::Percent)) {
        rulesBySelector_.clear();
        return false;
      }
      style.fontSize.unit = static_cast<CssUnit>(unit);
    }
    if (file.read(&style.fontFamily, sizeof(style.fontFamily)) != sizeof(style.fontFamily)) {
      rulesBySelector_.clear();
      return false;
    }
    {
      uint8_t dropCap[2];
      if (file.read(dropCap, sizeof(dropCap)) != sizeof(dropCap) || dropCap[0] > 1 || dropCap[1] > MAX_INITIAL_LETTER) {
        rulesBySelector_.clear();
        return false;
      }
      style.floatLeft = dropCap[0] != 0;
      style.initialLetter = dropCap[1];
    }
    {
      uint8_t textTransform = 0;
      if (file.read(&textTransform, 1) != 1 || textTransform > static_cast<uint8_t>(CssTextTransform::Unset)) {
        rulesBySelector_.clear();
        return false;
      }
      style.textTransform = static_cast<CssTextTransform>(textTransform);
      uint8_t fontVariant = 0;
      if (file.read(&fontVariant, 1) != 1 || fontVariant > static_cast<uint8_t>(CssFontVariant::Unset)) {
        rulesBySelector_.clear();
        return false;
      }
      style.fontVariant = static_cast<CssFontVariant>(fontVariant);
    }

    // Defend against caches that still carry empty rules (see store-time note):
    // an empty style contributes nothing to resolveStyle, so don't hold its heap.
    // internStyle() deduplicates identical styles into the shared pool (the heap saving).
    // `only` drops rules for tags/classes this chapter never uses before they cost any heap.
    if (style.anySet() && (!only || only->wants(selector))) {
      if (selector.find(':') != std::string::npos) {
        const CssPseudo pseudo =
            endsWithIgnoringCase(selector, FIRST_LINE_SUFFIX) ? CssPseudo::FirstLine : CssPseudo::FirstLetter;
        pseudoRules_ |= static_cast<uint8_t>(1u << static_cast<uint8_t>(pseudo));
      }
      rulesBySelector_.emplace_back(std::move(selector), internStyle(style));
    }
  }

  // Cache entries are written in (unordered) container order; restore the sorted
  // invariant that findRule()'s binary search relies on.
  std::sort(rulesBySelector_.begin(), rulesBySelector_.end(),
            [](const std::pair<std::string, uint16_t>& a, const std::pair<std::string, uint16_t>& b) {
              return a.first < b.first;
            });

  LOG_DBG("CSS", "Loaded %u/%u rules from cache%s (%u distinct styles)", (unsigned)rulesBySelector_.size(), ruleCount,
          cssHeapBail_ ? " (heap-capped)" : "", (unsigned)stylePool_.size());
  return true;
}

uint32_t CssParser::blockSelectorHash(const char* s, const size_t len) {
  uint32_t h = 2166136261u;
  for (size_t i = 0; i < len; i++) {
    h ^= static_cast<uint8_t>(std::tolower(static_cast<unsigned char>(s[i])));
    h *= 16777619u;
  }
  return h == 0 ? 1 : h;  // 0 is the "any tag" / "no class" marker
}

CssParser::VerticalBlockStyle CssParser::verticalBlockStyleOf(const CssStyle& css) {
  const auto emOf = [](const CssLength& l) { return l.unit == CssUnit::Em || l.unit == CssUnit::Rem ? l.value : 0.0f; };
  VerticalBlockStyle vs;
  if (css.defined.marginTop) vs.startEm = emOf(css.marginTop);
  if (css.defined.marginRight) vs.beforeEm = emOf(css.marginRight);
  if (css.defined.marginLeft) vs.afterEm = emOf(css.marginLeft);
  if (css.defined.paddingTop && css.defined.textIndent && emOf(css.textIndent) < 0) {
    vs.hangEm = emOf(css.paddingTop);
  }
  // A negative indent is the hanging form above, not a first-line indent.
  if (css.defined.textIndent) vs.indentEm = std::max(0.0f, emOf(css.textIndent));
  if (css.defined.textAlign && css.textAlign == CssTextAlign::Center) vs.alignCenter = true;
  // text-align: right/end is the foot of a vertical column.
  if (css.defined.textAlign && css.textAlign == CssTextAlign::Right) vs.alignEnd = true;
  // Physical TOP/RIGHT/BOTTOM/LEFT bits, the order the vertical engine draws them in.
  if (css.defined.borderTop && css.borderTop.visible()) vs.borderEdges |= 1 << 0;
  if (css.defined.borderRight && css.borderRight.visible()) vs.borderEdges |= 1 << 1;
  if (css.defined.borderBottom && css.borderBottom.visible()) vs.borderEdges |= 1 << 2;
  if (css.defined.borderLeft && css.borderLeft.visible()) vs.borderEdges |= 1 << 3;
  // font-size is not reported (fontScale32 stays 0): our renderer has no scaled glyph drawing, so
  // vertical text keeps the body size.
  return vs;
}

void CssParser::addVerticalRule(std::vector<VerticalBlockRule>& out, std::string_view selector, const CssStyle& css) {
  // The vertical engine matches a block by its own tag/class alone; compound selectors could
  // never match there and would spend entries of the bounded table.
  if (selector.empty() || selector.find_first_of(" >+~:[") != std::string_view::npos) return;
  const VerticalBlockStyle vs = verticalBlockStyleOf(css);
  if (!vs.any()) return;

  VerticalBlockRule rule;
  rule.style = vs;
  if (selector[0] == '.') {
    rule.classHash = blockSelectorHash(selector.data() + 1, selector.size() - 1);
  } else {
    const size_t dot = selector.find('.');
    rule.tagHash = blockSelectorHash(selector.data(), dot == std::string_view::npos ? selector.size() : dot);
    if (dot != std::string_view::npos) {
      rule.classHash = blockSelectorHash(selector.data() + dot + 1, selector.size() - dot - 1);
    }
  }

  // Same selector seen again: the later rule overrides per property.
  for (auto& entry : out) {
    if (entry.tagHash != rule.tagHash || entry.classHash != rule.classHash) continue;
    auto& existing = entry.style;
    if (vs.startEm > 0) existing.startEm = vs.startEm;
    if (vs.beforeEm > 0) existing.beforeEm = vs.beforeEm;
    if (vs.afterEm > 0) existing.afterEm = vs.afterEm;
    if (vs.hangEm > 0) existing.hangEm = vs.hangEm;
    if (vs.alignCenter || vs.alignEnd) {  // a later text-align replaces the earlier one
      existing.alignCenter = vs.alignCenter;
      existing.alignEnd = vs.alignEnd;
    }
    if (vs.borderEdges != 0) existing.borderEdges = vs.borderEdges;
    if (vs.indentEm >= 0) existing.indentEm = vs.indentEm;
    if (vs.fontScale32 != 0) {
      existing.fontScale32 = vs.fontScale32;
      existing.fontScaleOfParent = vs.fontScaleOfParent;
    }
    return;
  }
  // Within the capacity the caller reserved: growing it would need room for two copies.
  if (out.size() < out.capacity()) out.push_back(rule);
}

size_t CssParser::collectVerticalStyles(std::vector<VerticalBlockRule>& out, const size_t maxOut,
                                        const StylesheetFilter*) const {
  out.clear();
  // The bounded worst case in one allocation, rather than doubling up to maxOut. First, so a book
  // with no CSS cache still leaves the full capacity: the caller reads a short one as a heap
  // refusal (and builds the chapter unstyled). Checked right before: reserve() aborts on OOM.
  if (out.capacity() < maxOut) {
    if (heap_caps_get_largest_free_block(MALLOC_CAP_8BIT) < maxOut * sizeof(VerticalBlockRule) + 1024) return 0;
    out.reserve(maxOut);
  }
  if (cachePath.empty()) return 0;

  HalFile file;
  if (!Storage.openFileForRead("CSS", cachePath + rulesCache, file)) return 0;

  uint8_t version = 0;
  if (file.read(&version, 1) != 1 || version != CssParser::CSS_CACHE_VERSION) return 0;
  uint16_t ruleCount = 0;
  if (file.read(&ruleCount, sizeof(ruleCount)) != sizeof(ruleCount)) return 0;
  if (ruleCount > MAX_RULES) return 0;

  // Record layout, as loadFromCache() reads it: selector, 5 enum bytes, 11 lengths (float + unit),
  // display, verticalAlign, listStyleType, defined bits, border record, font-size length, font
  // family, float + initial-letter, text-transform + font-variant.
  std::string selector;
  for (uint16_t i = 0; i < ruleCount && out.size() < maxOut; i++) {
    uint16_t selectorLen = 0;
    if (file.read(&selectorLen, sizeof(selectorLen)) != sizeof(selectorLen)) break;
    if (selectorLen == 0 || selectorLen > MAX_SELECTOR_LENGTH) break;
    selector.resize(selectorLen);
    if (file.read(&selector[0], selectorLen) != selectorLen) break;

    uint8_t enums[5];  // textAlign, fontStyle, fontWeight, textDecoration, direction
    if (file.read(enums, sizeof(enums)) != sizeof(enums)) break;
    CssStyle css;
    bool lenOk = true;
    for (CssLength* l :
         {&css.textIndent, &css.marginTop, &css.marginBottom, &css.marginLeft, &css.marginRight, &css.paddingTop,
          &css.paddingBottom, &css.paddingLeft, &css.paddingRight, &css.imageHeight, &css.imageWidth}) {
      uint8_t unit = 0;
      if (file.read(&l->value, sizeof(float)) != sizeof(float) || file.read(&unit, 1) != 1 ||
          unit > static_cast<uint8_t>(CssUnit::Percent)) {
        lenOk = false;
        break;
      }
      l->unit = static_cast<CssUnit>(unit);
    }
    if (!lenOk) break;
    uint8_t tail[3];  // display, verticalAlign, listStyleType
    uint32_t definedBits = 0;
    uint8_t border[BORDER_RECORD_BYTES];
    uint8_t fontSizeUnit = 0;
    uint8_t dropCap[2];    // float, initial-letter: unused by vertical text
    uint8_t caseBytes[2];  // text-transform, font-variant: unused by vertical text
    if (file.read(tail, sizeof(tail)) != sizeof(tail) ||
        file.read(&definedBits, sizeof(definedBits)) != sizeof(definedBits) ||
        file.read(border, sizeof(border)) != sizeof(border) ||
        file.read(&css.fontSize.value, sizeof(float)) != sizeof(float) || file.read(&fontSizeUnit, 1) != 1 ||
        fontSizeUnit > static_cast<uint8_t>(CssUnit::Percent) ||
        file.read(&css.fontFamily, sizeof(css.fontFamily)) != sizeof(css.fontFamily) ||
        file.read(dropCap, sizeof(dropCap)) != sizeof(dropCap) ||
        file.read(caseBytes, sizeof(caseBytes)) != sizeof(caseBytes)) {
      break;
    }
    if (selector.find(':') != std::string::npos) continue;  // pseudo-elements: horizontal text only
    css.fontSize.unit = static_cast<CssUnit>(fontSizeUnit);
    css.textAlign = static_cast<CssTextAlign>(enums[0]);
    css.defined.textAlign = (definedBits & 1u << 0) != 0;
    css.defined.textIndent = (definedBits & 1u << 4) != 0;
    css.defined.marginTop = (definedBits & 1u << 5) != 0;
    css.defined.marginLeft = (definedBits & 1u << 7) != 0;
    css.defined.marginRight = (definedBits & 1u << 8) != 0;
    css.defined.paddingTop = (definedBits & 1u << 9) != 0;
    css.defined.fontSize = (definedBits & 1u << 26) != 0;
    // Border sides: width then style per side, as loadFromCache() reads them.
    css.defined.borderTop = (definedBits & 1u << 21) != 0;
    css.defined.borderRight = (definedBits & 1u << 22) != 0;
    css.defined.borderBottom = (definedBits & 1u << 23) != 0;
    css.defined.borderLeft = (definedBits & 1u << 24) != 0;
    size_t at = 0;
    for (CssBorderSide* side : {&css.borderTop, &css.borderRight, &css.borderBottom, &css.borderLeft}) {
      side->width = border[at++];
      side->style = border[at] <= static_cast<uint8_t>(CssBorderStyle::Dashed) ? static_cast<CssBorderStyle>(border[at])
                                                                               : CssBorderStyle::None;
      at++;
    }
    addVerticalRule(out, selector, css);
  }
  return out.size();
}

bool CssParser::extractStyleBlocks(const std::string& htmlPath, const std::string& cssPath) {
  HalFile in;
  if (!Storage.openFileForRead("CSS", htmlPath, in)) return false;
  HalFile out;
  bool opened = false;
  size_t written = 0;
  // A small state machine over the stream: outside, inside a <style ...> start tag, or in its body.
  static constexpr char OPEN[] = "<style";
  static constexpr char CLOSE[] = "</style";
  enum class State : uint8_t { Outside, StartTag, Body } state = State::Outside;
  size_t match = 0;  // how much of OPEN / CLOSE the bytes so far have matched
  char pending[sizeof(CLOSE)];
  uint8_t buf[256];
  int n;
  while ((n = in.read(buf, sizeof(buf))) > 0) {
    for (int i = 0; i < n; i++) {
      const char c = static_cast<char>(buf[i]);
      const char lower = (c >= 'A' && c <= 'Z') ? static_cast<char>(c - 'A' + 'a') : c;
      if (state == State::Outside) {
        if (lower == OPEN[match]) {
          if (++match == sizeof(OPEN) - 1) {
            state = State::StartTag;
            match = 0;
          }
        } else {
          match = lower == OPEN[0] ? 1 : 0;
        }
      } else if (state == State::StartTag) {
        if (c == '>') state = State::Body;
      } else {
        // Hold back what might begin </style; write it out once it turns out not to.
        if (lower == CLOSE[match]) {
          pending[match++] = c;
          if (match == sizeof(CLOSE) - 1) {
            state = State::Outside;
            match = 0;
            if (opened && out.write(reinterpret_cast<const uint8_t*>("\n"), 1) == 1) written++;
          }
          continue;
        }
        if (!opened) {
          if (!Storage.openFileForWrite("CSS", cssPath, out)) return false;
          opened = true;
        }
        if (written + match + 1 > MAX_CHAPTER_STYLE_BYTES) {
          LOG_ERR("CSS", "Chapter <style> past %u bytes; the rest is not applied",
                  static_cast<unsigned>(MAX_CHAPTER_STYLE_BYTES));
          return written > 0;
        }
        if (match > 0) {
          out.write(reinterpret_cast<const uint8_t*>(pending), match);
          written += match;
          match = 0;
          if (lower == CLOSE[0]) {
            pending[match++] = c;
            continue;
          }
        }
        out.write(reinterpret_cast<const uint8_t*>(&c), 1);
        written++;
      }
    }
  }
  return written > 0;
}

size_t CssParser::appendChapterVerticalStyles(const std::string& htmlPath, std::vector<VerticalBlockRule>& out) {
  clear();
  const std::string tmp = cachePath + "/.chapter.css";
  bool loaded = false;
  if (extractStyleBlocks(htmlPath, tmp)) {
    HalFile file;
    loaded = Storage.openFileForRead("CSS", tmp, file) && loadFromStream(file);
    file.close();  // before the remove below
  }
  Storage.remove(tmp.c_str());
  if (!loaded) {
    clear();
    return 0;
  }
  const size_t before = out.size();
  for (const auto& rule : rulesBySelector_) addVerticalRule(out, rule.first, stylePool_[rule.second]);
  clear();
  return out.size() - before;
}
