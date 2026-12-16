#include "PageTextExtractor.h"

#include <Utf8.h>

#include "Page.h"
#include "VerticalParsedText.h"

namespace {

void encodeUtf8(uint32_t cp, std::string& out) {
  if (cp < 0x80) {
    out.push_back(static_cast<char>(cp));
  } else if (cp < 0x800) {
    out.push_back(static_cast<char>(0xC0 | (cp >> 6)));
    out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
  } else if (cp < 0x10000) {
    out.push_back(static_cast<char>(0xE0 | (cp >> 12)));
    out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
    out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
  } else {
    out.push_back(static_cast<char>(0xF0 | (cp >> 18)));
    out.push_back(static_cast<char>(0x80 | ((cp >> 12) & 0x3F)));
    out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
    out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
  }
}

}  // namespace

std::string PageTextExtractor::fromVerticalPage(const VerticalPage& page, const int fontStyle) {
  std::string text;
  text.reserve(page.glyphs.size() * 3);

  uint32_t prevParagraph = UINT32_MAX;
  for (const auto& g : page.glyphs) {
    if (fontStyle >= 0 && (g.style & 0x03) != fontStyle) continue;
    if (g.paragraphIndex != prevParagraph) {
      if (prevParagraph != UINT32_MAX) {
        text.push_back('\n');
      }
      prevParagraph = g.paragraphIndex;
    }

    // BOTH run kinds store their text in rotatedRunText and leave codepoint == 0. Letting
    // UprightRun (tate-chu-yoko digits) fall through to encodeUtf8(0) embedded a NUL byte in
    // the returned string -- every c_str() consumer (the render prewarm!) silently truncated
    // there, so most of the page missed the selected font's prewarm and fell back to the
    // companion font mid-page (confirmed on-device: Kyokasho page flipping to NotoSans after
    // the first tate-chu-yoko number).
    if (g.renderKind == VerticalGlyph::RotatedRun || g.renderKind == VerticalGlyph::UprightRun) {
      const std::string& runText = page.glyphTextStr(g);
      if (!runText.empty()) {
        text += runText;
      }
      continue;
    }
    if (g.codepoint == 0) continue;  // never emit NUL into a string with c_str() consumers
    if (VerticalParsedText::isImageMarker(g.codepoint)) continue;  // an inline image, not text

    encodeUtf8(g.codepoint, text);

    // Furigana readings render as real glyphs (smaller font, same family) -- include them so
    // the prewarm covers them too; otherwise every ruby character is an on-demand SD read
    // through the 8-slot overflow ring on EVERY page render (measured: 120 reads, ~750ms/page
    // on a furigana-dense book).
    const std::string& rubyText = page.glyphTextStr(g);
    if (!rubyText.empty()) {
      text += rubyText;
    }
  }

  return text;
}

std::string PageTextExtractor::fromHorizontalPage(const Page& page) {
  std::string text;
  for (const auto& el : page.elements) {
    if (el->getTag() != TAG_PageLine) continue;
    const auto& line = static_cast<const PageLine&>(*el);
    if (!line.getBlock()) continue;
    const auto& block = line.getBlock();
    for (uint16_t i = 0; i < block->wordCount(); i++) {
      if (!text.empty()) text += " ";
      text += block->wordText(i);
    }
  }
  return text;
}

std::string PageTextExtractor::forTranslation(const VerticalPage& page, const bool ruby) {
  std::string text;
  text.reserve(page.glyphs.size() * 3);
  uint32_t prevParagraph = UINT32_MAX;
  // An open ruby group: its base is in `text`, its reading collects here until the group ends.
  bool inGroup = false;
  std::string reading;
  const auto closeGroup = [&] {
    if (!inGroup) return;
    text += "<rt>";
    text += reading;
    text += "</rt></ruby>";
    inGroup = false;
    reading.clear();
  };
  for (const auto& g : page.glyphs) {
    if (g.paragraphIndex != prevParagraph) {
      closeGroup();
      if (prevParagraph != UINT32_MAX) text.push_back('\n');
      prevParagraph = g.paragraphIndex;
    }
    if (g.renderKind == VerticalGlyph::RotatedRun || g.renderKind == VerticalGlyph::UprightRun) {
      closeGroup();
      text += page.glyphTextStr(g);
      continue;
    }
    if (g.codepoint == 0 || VerticalParsedText::isImageMarker(g.codepoint)) continue;
    if (ruby) {
      // A reading starts a group on its glyph; RUBY_CONTINUE glyphs carry on the group before.
      const bool follower = (g.style & EpdFontFamily::RUBY_CONTINUE) != 0;
      const std::string& annotation = page.glyphTextStr(g);
      if (!follower) closeGroup();
      if (!follower && !annotation.empty()) {
        text += "<ruby>";
        inGroup = true;
      }
      if (inGroup) reading += annotation;
    }
    // Kinsoku::verticalFormOf turns curly quotes into the corner forms U+FE41-FE44.
    uint32_t cp = g.codepoint;
    switch (cp) {
      case 0xFE41:
        cp = 0x201C;
        break;
      case 0xFE42:
        cp = 0x201D;
        break;
      case 0xFE43:
        cp = 0x2018;
        break;
      case 0xFE44:
        cp = 0x2019;
        break;
      default:
        break;
    }
    encodeUtf8(cp, text);
  }
  closeGroup();
  return text;
}

std::string PageTextExtractor::forTranslation(const Page& page, const bool ruby) {
  std::string text;
  for (const auto& el : page.elements) {
    if (el->getTag() != TAG_PageLine) continue;
    const auto& block = static_cast<const PageLine&>(*el).getBlock();
    if (!block) continue;
    if (block->isParagraphStart() && !text.empty()) text.push_back('\n');
    const auto& rubies = block->getRubyTexts();
    // The group's reading sits on its first word; RUBY_CONTINUE words belong to the same base.
    const std::string* reading = nullptr;
    for (uint16_t i = 0; i < block->wordCount(); i++) {
      const char* word = block->wordText(i);
      const bool follower = (block->wordStyle(i) & EpdFontFamily::RUBY_CONTINUE) != 0;
      if (reading && !follower) {
        text += "<rt>" + *reading + "</rt></ruby>";
        reading = nullptr;
      }
      if (!text.empty() && text.back() != '\n' && text.back() != '>' && utf8NeedsSpaceBetween(text, word)) text += ' ';
      if (ruby && !follower && i < rubies.size() && !rubies[i].empty()) {
        text += "<ruby>";
        reading = &rubies[i];
      }
      text += word;
    }
    if (reading) text += "<rt>" + *reading + "</rt></ruby>";
  }
  return text;
}
