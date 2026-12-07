#include <cstdio>
#include <cstring>

#include "TextBookInternal.h"

namespace textbook {

std::string partHref(const uint16_t index) {
  char name[16];
  snprintf(name, sizeof(name), "p%04u.xhtml", static_cast<unsigned>(index));
  return name;
}

bool isPartHref(const std::string_view href) {
  if (href.size() != 11 || href[0] != 'p' || href.substr(5) != ".xhtml") return false;
  for (size_t i = 1; i < 5; i++) {
    if (href[i] < '0' || href[i] > '9') return false;
  }
  return true;
}

namespace detail {

bool LineReader::fill() {
  if (eof) return false;
  const int n = src.read(buf.get(), BUF_SIZE);
  if (n < 0) readError = true;
  if (n <= 0) {
    eof = true;
    return false;
  }
  len = static_cast<size_t>(n);
  pos = 0;
  if (!started) {
    started = true;
    if (len >= 3 && buf[0] == 0xEF && buf[1] == 0xBB && buf[2] == 0xBF) pos = 3;
  }
  return true;
}

namespace {
// Length of the valid UTF-8 sequence at text[i] that is also an XML character, or 0.
size_t validSequenceAt(const std::string& text, const size_t i) {
  const auto b = static_cast<uint8_t>(text[i]);
  if (b < 0x80) return 1;
  if (b < 0xC2 || b > 0xF4) return 0;
  const size_t need = b <= 0xDF ? 2 : b <= 0xEF ? 3 : 4;
  if (i + need > text.size()) return 0;
  uint32_t cp = b & (need == 2 ? 0x1F : need == 3 ? 0x0F : 0x07);
  for (size_t k = 1; k < need; k++) {
    const auto c = static_cast<uint8_t>(text[i + k]);
    if ((c & 0xC0) != 0x80) return 0;
    cp = (cp << 6) | (c & 0x3F);
  }
  const uint32_t minimum = need == 2 ? 0x80 : need == 3 ? 0x800 : 0x10000;
  const bool valid =
      cp >= minimum && cp <= 0x10FFFF && !(cp >= 0xD800 && cp <= 0xDFFF) && cp != 0xFFFE && cp != 0xFFFF;
  return valid ? need : 0;
}

// The parts are declared UTF-8 and expat stops at the first invalid byte, so every byte that
// does not start a complete, valid sequence becomes U+FFFD. A valid line is left untouched.
void repairUtf8(std::string& line) {
  size_t i = 0;
  size_t n = 0;
  while (i < line.size() && (n = validSequenceAt(line, i)) != 0) i += n;
  if (i == line.size()) return;
  std::string repaired;
  repaired.reserve(line.size() + 8);
  repaired.append(line, 0, i);
  while (i < line.size()) {
    n = validSequenceAt(line, i);
    if (n == 0) {
      repaired += "\xEF\xBF\xBD";
      i++;
    } else {
      repaired.append(line, i, n);
      i += n;
    }
  }
  line.swap(repaired);
}
}  // namespace

bool LineReader::next(std::string& line, bool& partial, size_t& bytes) {
  const bool got = nextRaw(line, partial, bytes);
  if (!carry.empty()) {
    line.insert(0, carry);
    carry.clear();
  }
  if (!got) return !line.empty();
  if (partial) {
    // A piece cut at the size limit can end inside a character: hand its start to the next piece.
    const size_t size = line.size();
    for (size_t back = 1; back <= 3 && back <= size; back++) {
      const auto b = static_cast<uint8_t>(line[size - back]);
      if ((b & 0xC0) == 0x80) continue;
      const size_t need = b >= 0xF0 ? 4 : b >= 0xE0 ? 3 : b >= 0xC0 ? 2 : 1;
      if (need > back) {
        carry.assign(line, size - back, back);
        line.resize(size - back);
      }
      break;
    }
  }
  repairUtf8(line);
  return true;
}

bool LineReader::nextRaw(std::string& line, bool& partial, size_t& bytes) {
  line.clear();
  partial = false;
  bytes = 0;
  bool any = false;
  while (true) {
    if (pos >= len && !fill()) return any;
    any = true;
    const auto* start = buf.get() + pos;
    const auto* nl = static_cast<const uint8_t*>(memchr(start, '\n', len - pos));
    const size_t take = nl ? static_cast<size_t>(nl - start) : len - pos;
    const size_t room = MAX_LINE_BYTES - line.size();
    if (take > room) {
      line.append(reinterpret_cast<const char*>(start), room);
      pos += room;
      bytes += room;
      partial = true;
      return true;
    }
    line.append(reinterpret_cast<const char*>(start), take);
    pos += take;
    bytes += take;
    if (nl) {
      pos++;
      bytes++;
      if (!line.empty() && line.back() == '\r') line.pop_back();
      return true;
    }
  }
}

void appendEscaped(std::string& out, const std::string_view text) {
  for (const char c : text) {
    switch (c) {
      case '&':
        out += "&amp;";
        break;
      case '<':
        out += "&lt;";
        break;
      case '>':
        out += "&gt;";
        break;
      default:
        if (static_cast<uint8_t>(c) < 0x20 && c != '\t') {
          out += ' ';
        } else {
          out += c;
        }
    }
  }
}

void appendEscapedAttr(std::string& out, const std::string_view text) {
  for (const char c : text) {
    if (c == '"') {
      out += "&quot;";
    } else {
      appendEscaped(out, std::string_view(&c, 1));
    }
  }
}

void appendPlainText(std::string& out, const std::string_view text, SpaceState& st) {
  for (const char c : text) {
    if (c == ' ') {
      if (st.atLineStart) {
        out += "&#160;";
      } else {
        st.pendingSpaces++;
      }
      continue;
    }
    if (st.pendingSpaces > 0) {
      for (size_t s = 1; s < st.pendingSpaces; s++) out += "&#160;";
      out += ' ';
      st.pendingSpaces = 0;
    }
    st.atLineStart = false;
    appendEscaped(out, std::string_view(&c, 1));
  }
}

void finishPlainLine(std::string&, SpaceState& st) {
  st.atLineStart = true;
  st.pendingSpaces = 0;
}

void appendPartHeader(std::string& out, const std::string_view title) {
  out += "<?xml version=\"1.0\" encoding=\"utf-8\"?>\n<html xmlns=\"http://www.w3.org/1999/xhtml\"><head><title>";
  appendEscaped(out, title);
  out += "</title></head><body>\n";
}

void appendPartFooter(std::string& out) { out += "</body></html>\n"; }

}  // namespace detail
}  // namespace textbook
