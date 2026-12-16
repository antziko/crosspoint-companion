#include "TextBlock.h"

#include <BidiUtils.h>
#include <EpdFontData.h>
#include <GfxRenderer.h>
#include <Logging.h>
#include <Memory.h>
#include <Serialization.h>

#include <cstring>
#include <string_view>

#include "../../../../src/fontIds.h"
#include "../CjkBreaks.h"
#include "WordFont.h"

size_t TextBlock::arenaSize(const uint16_t wordCount, const bool hasFocus, const bool hasSize,
                            const uint16_t textBytes) {
  // Layout documented in TextBlock.h: 16-bit arrays first, then 8-bit arrays, then text.
  size_t size = static_cast<size_t>(wordCount) * (sizeof(uint16_t) + sizeof(int16_t) + sizeof(uint8_t));
  if (hasFocus) {
    size += static_cast<size_t>(wordCount) * (sizeof(uint16_t) + sizeof(uint8_t));
  }
  if (hasSize) size += wordCount;
  return size + textBytes;
}

void TextBlock::bindArenaPointers() {
  uint8_t* base = arena.get();
  const size_t wc = numWords;
  textOffArr = reinterpret_cast<const uint16_t*>(base);
  xposArr = reinterpret_cast<const int16_t*>(base + wc * 2);
  size_t off = wc * 4;
  if (focusPresent) {
    focusSuffixXArr = reinterpret_cast<const uint16_t*>(base + off);
    off += wc * 2;
  }
  stylesArr = base + off;
  off += wc;
  if (focusPresent) {
    focusBoundaryArr = base + off;
    off += wc;
  }
  if (sizePresent) {
    wordSizeArr = base + off;
    off += wc;
  }
  textArr = reinterpret_cast<const char*>(base + off);
}

TextBlock::TextBlock(const std::vector<std::string>& words, const std::vector<int16_t>& wordXpos,
                     const std::vector<EpdFontFamily::Style>& wordStyles, const std::vector<uint8_t>& focusBoundary,
                     const std::vector<uint16_t>& focusSuffixX, const BlockStyle& blockStyle,
                     std::vector<std::string> rubyTexts, std::vector<LinkSpan> linkSpans,
                     const std::vector<uint8_t>& wordSizes)
    : blockStyle(blockStyle), rubyTexts(std::move(rubyTexts)), linkSpans(std::move(linkSpans)) {
  // Same invariant as deserialize(): a block never holds an all-empty rubyTexts, so a
  // ruby-less line costs nothing beyond its arena. The layout engine hands one over for
  // every line it extracts, ruby or not; release it here rather than carrying it for the
  // block's lifetime. Move-assigning an empty vector frees the buffer (clear() would not).
  if (!hasRuby()) {
    this->rubyTexts = std::vector<std::string>{};
  }

  // Focus annotations are optional: empty vectors mean no word in this block has a split.
  // When present, they must be sized in lockstep with words[].
  const bool hasFocus = !focusBoundary.empty();
  bool hasSize = false;
  for (const uint8_t v : wordSizes) hasSize = hasSize || v != 0;
  if (hasSize && wordSizes.size() != words.size()) {
    LOG_ERR("TXB", "Construction failed: size mismatch (words=%u, sizes=%u)", static_cast<uint32_t>(words.size()),
            static_cast<uint32_t>(wordSizes.size()));
    isValid = false;
    return;
  }
  if (words.size() != wordXpos.size() || words.size() != wordStyles.size() || words.size() > 10000 ||
      (hasFocus && (words.size() != focusBoundary.size() || words.size() != focusSuffixX.size()))) {
    LOG_ERR("TXB", "Construction failed: size mismatch (words=%u, xpos=%u, styles=%u, boundary=%u, suffixX=%u)",
            static_cast<uint32_t>(words.size()), static_cast<uint32_t>(wordXpos.size()),
            static_cast<uint32_t>(wordStyles.size()), static_cast<uint32_t>(focusBoundary.size()),
            static_cast<uint32_t>(focusSuffixX.size()));
    isValid = false;
    return;
  }

  numWords = static_cast<uint16_t>(words.size());
  focusPresent = hasFocus;
  sizePresent = hasSize;
  if (numWords == 0) {
    return;  // valid empty block, no arena
  }

  // Pass 1: total text size, one NUL per word. A line is at most a physical
  // row of the page, so uint16_t offsets are ample; reject anything larger.
  size_t totalText = 0;
  for (const auto& w : words) totalText += w.size() + 1;
  if (totalText > UINT16_MAX) {
    LOG_ERR("TXB", "Construction failed: text size %u exceeds arena limit", static_cast<uint32_t>(totalText));
    numWords = 0;
    focusPresent = false;
    sizePresent = false;
    isValid = false;
    return;
  }
  textBytes = static_cast<uint16_t>(totalText);

  const size_t size = arenaSize(numWords, focusPresent, sizePresent, textBytes);
  arena = makeUniqueNoThrow<uint8_t[]>(size);
  if (!arena) {
    // Shed rebuildable caches (SD-font mini data, render glyph cache) and retry once before
    // declaring the line lost. They re-fault from SD/flash on the next glyph access.
    reclaimHeap(size + 4 * 1024);
    arena = makeUniqueNoThrow<uint8_t[]>(size);
  }
  if (!arena) {
    LOG_ERR("TXB", "OOM: arena %u bytes", static_cast<uint32_t>(size));
    numWords = 0;
    textBytes = 0;
    focusPresent = false;
    sizePresent = false;
    isValid = false;
    return;
  }
  bindArenaPointers();

  // Pass 2: fill. Mutable aliases of the const views bound above.
  auto* textOff = const_cast<uint16_t*>(textOffArr);
  auto* xpos = const_cast<int16_t*>(xposArr);
  auto* styles = const_cast<uint8_t*>(stylesArr);
  auto* text = const_cast<char*>(textArr);
  uint16_t off = 0;
  for (uint16_t i = 0; i < numWords; i++) {
    textOff[i] = off;
    xpos[i] = wordXpos[i];
    styles[i] = static_cast<uint8_t>(wordStyles[i]);
    memcpy(text + off, words[i].data(), words[i].size());
    off += static_cast<uint16_t>(words[i].size());
    text[off++] = '\0';
  }
  if (focusPresent) {
    auto* suffixX = const_cast<uint16_t*>(focusSuffixXArr);
    auto* boundary = const_cast<uint8_t*>(focusBoundaryArr);
    for (uint16_t i = 0; i < numWords; i++) {
      suffixX[i] = focusSuffixX[i];
      boundary[i] = focusBoundary[i];
    }
  }
  if (sizePresent) memcpy(const_cast<uint8_t*>(wordSizeArr), wordSizes.data(), numWords);
}

bool TextBlock::hasRuby() const {
  for (const auto& rt : rubyTexts) {
    if (!rt.empty()) return true;
  }
  return false;
}

void TextBlock::wordPlacements(const GfxRenderer& renderer, const int sectionFontId, const int x, const int y,
                               const bool suppressRuby, std::vector<WordPlacement>& out) const {
  out.clear();
  if (!isValid) return;
  const int fontId = blockFontId(sectionFontId);
  const int wordY = y + (suppressRuby ? 0 : getRubyShift(renderer.getFontAscenderSize(fontId)));
  out.reserve(numWords);
  for (uint16_t i = 0; i < numWords; i++) {
    out.push_back({static_cast<int16_t>(xposArr[i] + x), static_cast<int16_t>(wordY), fontId, wordSize(i)});
  }
}

void TextBlock::render(const GfxRenderer& renderer, const int sectionFontId, const int x, const int y) const {
  if (!isValid) {
    LOG_ERR("TXB", "Render skipped: invalid block");
    return;
  }
  const int fontId = blockFontId(sectionFontId);

  const int8_t tracking = blockStyle.characterSpacing;

  const bool scanning = renderer.isFontCacheScanning();
  const int ascender = renderer.getFontAscenderSize(fontId);
  // Loop-invariant: hoisted out of the word loop so rubyTexts is scanned once,
  // not once per word.
  const int rubyShift = getRubyShift(ascender);

  // Grayscale strip passes render the whole page once per strip band, and each
  // out-of-band word would still run shaping and measurement before the
  // per-glyph cull drops it. Skip the entire line when its ink cannot reach the
  // active band; the query is always true outside strip mode, so full-page
  // passes are unaffected. Ruby hangs above the line top by its shift, and the
  // band below covers a full descent margin, so it over-approximates the ink.
  // A CenterRaised combining mark is lifted until its bottom clears the base
  // glyph's top by MIN_GAP_PX (raiseAboveBase), and a mark's ink can reach the
  // ascender, so line ink can rise that far above the line top too. The box
  // spans the full width: a negative text-indent puts ink left of x, and in
  // portrait the strip bands run along logical X.
  const int topOverhang = rubyShift + ascender + combiningMark::MIN_GAP_PX;
  if (!renderer.glyphIntersectsStrip(0, y - topOverhang, renderer.getScreenWidth(), y + rubyShift + 2 * ascender)) {
    return;
  }

  // Resolve ruby positions. Layout (extractLine) has already reserved extraStartOffset on the
  // left and extraEndOffset on the right, so the centered rubyX is always within the page margins.
  struct RubyDrawInfo {
    int x = 0;  // spread == 0: centered x. spread > 0: left edge of the base text.
    std::string_view text;
    BidiUtils::BidiBaseDir baseDir{};
    // ruby-align: space-around. >0 when the ruby is narrower than its base: the width difference
    // to distribute over the ruby tokens. 0 means plain centering.
    int spread = 0;
    // Gap before the first and after the last ruby token. Uncapped it is spread / 2n, but it is
    // limited to half a base character; the inner gaps absorb the remainder.
    int edge = 0;
    std::vector<size_t> breaks;  // token boundaries inside `text` (see CjkBreaks)
  };
  // Copies ruby token k of s (tokens are delimited by br) into out.
  const auto rubyToken = [](std::string_view s, const std::vector<size_t>& br, const size_t k, std::string& out) {
    const size_t b = k == 0 ? 0 : br[k - 1];
    const size_t e = k == br.size() ? s.size() : br[k];
    out.assign(s.data() + b, e - b);
  };
  const bool blockHasRuby = hasRuby();
  std::vector<RubyDrawInfo> rubies;
  if (blockHasRuby && !scanning) {
    const GfxRenderer::SupScaleScope rubyScope(renderer);
    rubies.resize(numWords);
    for (uint16_t i = 0; i < numWords; i++) {
      if (i < rubyTexts.size() && !rubyTexts[i].empty() && (wordStyle(i) & EpdFontFamily::RUBY_CONTINUE) == 0) {
        int groupWordCount = 1;
        while (i + groupWordCount < numWords && (wordStyle(i + groupWordCount) & EpdFontFamily::RUBY_CONTINUE) != 0) {
          groupWordCount++;
        }
        // Whole-string width: the same measure layout uses to decide whether the ruby overhangs.
        const int rubyWidth = renderer.getTextAdvanceX(fontId, rubyTexts[i].c_str(), EpdFontFamily::SUP, tracking);
        const int leaderWordX = xposArr[i] + x;
        const auto baseDir =
            static_cast<BidiUtils::BidiBaseDir>(BidiUtils::detectParagraphLevel(wordText(i), blockStyle.isRtl ? 1 : 0));

        const int lastWordIdx = i + groupWordCount - 1;
        const int lastWordWidth =
            renderer.getTextAdvanceX(fontId, wordText(lastWordIdx), wordStyle(lastWordIdx), tracking);
        const int groupActualWidth = (xposArr[lastWordIdx] + lastWordWidth) - xposArr[i];

        RubyDrawInfo& info = rubies[i];
        info.text = rubyTexts[i];
        info.baseDir = baseDir;
        info.x = leaderWordX - (rubyWidth - groupActualWidth) / 2;  // default: centered

        // CSS Ruby ruby-align: space-around. When the ruby is narrower than its base, the free space is
        // split so that each gap between ruby characters is twice the gap at either end; the centers
        // still coincide. A ruby with a single token (e.g. Latin text) degenerates to centering.
        if (rubyWidth < groupActualWidth) {
          auto breaks = CjkBreaks::characterBreakByteOffsets(rubyTexts[i]);
          if (!breaks.empty()) {
            int tokenSum = 0;
            std::string tok;
            for (size_t k = 0; k <= breaks.size(); ++k) {
              rubyToken(info.text, breaks, k, tok);
              tokenSum += renderer.getTextAdvanceX(fontId, tok.c_str(), EpdFontFamily::SUP, tracking);
            }
            if (tokenSum < groupActualWidth) {
              // Count base characters (UTF-8 lead bytes) to get the average base character width.
              int baseChars = 0;
              for (int k = 0; k < groupWordCount; ++k) {
                for (const char* p = wordText(i + k); *p; ++p) {
                  if ((static_cast<uint8_t>(*p) & 0xC0) != 0x80) baseChars++;
                }
              }
              baseChars = std::max(baseChars, 1);
              // CSS Ruby: the start/end spacing is capped at half the size of one base character.
              const int edgeCap = groupActualWidth / (2 * baseChars);

              const int n = static_cast<int>(breaks.size()) + 1;
              info.x = leaderWordX;
              info.spread = groupActualWidth - tokenSum;
              info.edge = std::min(info.spread / (2 * n), edgeCap);
              info.breaks = std::move(breaks);
            }
          }
        }
        i += groupWordCount - 1;
      }
    }
  }

  struct DecorationLineTracker {
    EpdFontFamily::Style style;
    int yOffset;
    int startX = -1;
    int endX = -1;
    int yPos = 0;

    bool active() const { return startX != -1; }
    void reset() {
      startX = -1;
      endX = -1;
      yPos = 0;
    }
  };

  DecorationLineTracker decorationLines[] = {
      {EpdFontFamily::UNDERLINE, ascender + 2},
      {EpdFontFamily::STRIKETHROUGH, ascender * 4 / 5},
  };

  const auto flushDecoration = [&](DecorationLineTracker& line) {
    if (line.active()) {
      renderer.drawLine(line.startX, line.yPos, line.endX, line.yPos, 2, true);
      line.reset();
    }
  };
  const auto flushDecorations = [&]() {
    for (auto& line : decorationLines) {
      flushDecoration(line);
    }
  };

  for (uint16_t i = 0; i < numWords; i++) {
    const char* word = wordText(i);
    const int wordX = xposArr[i] + x;
    const EpdFontFamily::Style currentStyle = wordStyle(i);
    const auto baseDir =
        static_cast<BidiUtils::BidiBaseDir>(BidiUtils::detectParagraphLevel(word, blockStyle.isRtl ? 1 : 0));
    const uint8_t boundary = focusBoundary(i);

    // SUP/SUB shift the baseline passed to drawText; the glyph is also scaled 50% inside
    // drawText, so these offsets are chosen relative to the full-size ascender:
    //   SUP: raise by 40% of ascender — sits clearly above the cap-height
    //   SUB: lower by 25% of ascender — descends below baseline without clashing with ascenders below
    // A word in its own size (WordFont) sits on the line's baseline.
    const WordFont::Fonts wf = WordFont::resolve(fontId, sectionFontId, wordSize(i));
    const int wordFontId = wf.fontId;
    const int sizeDrop = WordFont::baselineDrop(renderer, fontId, wordFontId);
    int wordY = y + rubyShift + sizeDrop;
    if ((currentStyle & EpdFontFamily::SUP) != 0) {
      wordY -= ascender * 2 / 5;
    } else if ((currentStyle & EpdFontFamily::SUB) != 0) {
      wordY += ascender / 4;
    }

    const int drawX = wordX;

    if (wf.smallFontId != 0) {
      WordFont::drawSmallCaps(renderer, wf, drawX, wordY, word, wordTextLen(i),
                              static_cast<EpdFontFamily::Style>(currentStyle & ~EpdFontFamily::HEAVY), tracking);
    } else if (boundary > 0) {
      // Focus split: draw bold prefix, then the regular suffix at a pre-computed x offset.
      // The bold prefix is bounded to 9 codepoints by the clamp on targetBoldChars in
      // ParsedText::addWord; 9 UTF-8 codepoints occupy at most 9 * 4 = 36 bytes, +1 for null = 37.
      // suffixX is computed at cache-creation time to avoid font metric lookups at render time.
      static constexpr size_t MAX_FOCUS_PREFIX_BYTES = 9 * 4 + 1;
      char boldBuf[40];
      static_assert(sizeof(boldBuf) >= MAX_FOCUS_PREFIX_BYTES,
                    "boldBuf too small for max focus prefix (9 codepoints * 4 UTF-8 bytes + null)");
      const auto boldStyle = static_cast<EpdFontFamily::Style>(currentStyle | EpdFontFamily::BOLD);
      const size_t boldLen =
          std::min<size_t>({static_cast<size_t>(boundary), static_cast<size_t>(wordTextLen(i)), sizeof(boldBuf) - 1});
      memcpy(boldBuf, word, boldLen);
      boldBuf[boldLen] = '\0';
      renderer.drawText(fontId, drawX, wordY, boldBuf, true, boldStyle, baseDir, tracking);
      const int suffixX = drawX + focusSuffixXArr[i];
      renderer.drawText(fontId, suffixX, wordY, word + boldLen, true, currentStyle, baseDir, tracking);
    } else if ((currentStyle & EpdFontFamily::HEAVY) != 0) {
      // Heavier than the face's bold: struck twice, a pixel apart.
      const auto drawStyle = static_cast<EpdFontFamily::Style>(currentStyle & ~EpdFontFamily::HEAVY);
      renderer.drawText(wordFontId, drawX, wordY, word, true, drawStyle, baseDir, tracking);
      renderer.drawText(wordFontId, drawX + 1, wordY, word, true, drawStyle, baseDir, tracking);
    } else {
      renderer.drawText(wordFontId, drawX, wordY, word, true, currentStyle, baseDir, tracking);
    }

    // Horizontal ruby text rendering
    if (blockHasRuby && i < rubyTexts.size() && !rubyTexts[i].empty() &&
        (wordStyle(i) & EpdFontFamily::RUBY_CONTINUE) == 0) {
      const GfxRenderer::SupScaleScope rubyScope(renderer);
      if (scanning) {
        renderer.drawText(fontId, 0, 0, rubyTexts[i].c_str(), true, EpdFontFamily::SUP);
      } else {
        const int rubyY = wordY - ascender - rubyGap(ascender);
        const RubyDrawInfo& ruby = rubies[i];
        if (ruby.spread == 0) {
          renderer.drawText(fontId, ruby.x, rubyY, rubyTexts[i].c_str(), true, EpdFontFamily::SUP, ruby.baseDir,
                            tracking);
        } else {
          // The edge gap is capped (see layout), so the remaining space is split evenly over the n-1
          // gaps between tokens. Token k starts after the edge gap plus k inner gaps. Computed from k
          // rather than by accumulating a rounded gap, so rounding error does not build up.
          const int n = static_cast<int>(ruby.breaks.size()) + 1;  // n >= 2 here
          const int innerTotal = ruby.spread - 2 * ruby.edge;
          int pen = 0;
          std::string tok;
          for (int k = 0; k < n; ++k) {
            const int tokenIndex = ruby.baseDir == BidiUtils::BidiBaseDir::RTL ? n - 1 - k : k;
            rubyToken(ruby.text, ruby.breaks, static_cast<size_t>(tokenIndex), tok);
            const int gx = ruby.x + pen + ruby.edge + (innerTotal * k + (n - 1) / 2) / (n - 1);
            renderer.drawText(fontId, gx, rubyY, tok.c_str(), true, EpdFontFamily::SUP, ruby.baseDir, tracking);
            pen += renderer.getTextAdvanceX(fontId, tok.c_str(), EpdFontFamily::SUP, tracking);
          }
        }
      }
    }

    if (scanning) {
      continue;
    }

    if (EpdFontFamily::hasTextDecoration(currentStyle)) {
      int lineStartX = drawX;
      // Pen advance, not ink extent: the rule has to span what drawText actually advanced,
      // tracking included. Rendered mode keeps it off the advance-only SD fast path, and
      // getTextAdvanceX already halves SUP/SUB advances itself.
      int lineWidth = wf.smallFontId != 0
                          ? WordFont::smallCapsAdvance(renderer, wf, word, wordTextLen(i), currentStyle, tracking)
                          : renderer.getTextAdvanceX(wordFontId, word, currentStyle, tracking, baseDir,
                                                     GfxRenderer::TextMeasureMode::Rendered);

      // Do not decorate the synthetic em-space used for paragraph indentation.
      if (wordTextLen(i) >= 3 && static_cast<uint8_t>(word[0]) == 0xE2 && static_cast<uint8_t>(word[1]) == 0x80 &&
          static_cast<uint8_t>(word[2]) == 0x83) {
        const char* visibleText = word + 3;
        lineStartX += renderer.getTextAdvanceX(fontId, "\xe2\x80\x83", currentStyle, tracking, baseDir,
                                               GfxRenderer::TextMeasureMode::Rendered);
        lineWidth = renderer.getTextAdvanceX(fontId, visibleText, currentStyle, tracking, baseDir,
                                             GfxRenderer::TextMeasureMode::Rendered);
      }

      for (auto& line : decorationLines) {
        if ((currentStyle & line.style) == 0) {
          flushDecoration(line);
          continue;
        }

        const int lineY = wordY - sizeDrop + line.yOffset;
        if (line.active() && line.yPos != lineY) {
          flushDecoration(line);
        }
        if (!line.active()) {
          line.startX = lineStartX;
          line.yPos = lineY;
        }
        line.endX = lineStartX + lineWidth;
      }
    } else {
      flushDecorations();
    }
  }
  flushDecorations();
}

bool TextBlock::serialize(HalFile& file) const {
  if (!isValid) {
    LOG_ERR("TXB", "Serialization failed: invalid block");
    return false;
  }

  // Word data: scalars, then the arena verbatim -- its in-memory layout is
  // exactly the on-disk layout (see TextBlock.h), so one write covers all
  // per-word arrays and the text blob.
  serialization::writePod(file, numWords);
  serialization::writePod(
      file, static_cast<uint8_t>((focusPresent ? 1 : 0) | (hasInlineImages() ? 2 : 0) | (sizePresent ? 4 : 0)));
  serialization::writePod(file, textBytes);
  if (numWords > 0) {
    const size_t size = arenaSize(numWords, focusPresent, sizePresent, textBytes);
    if (file.write(arena.get(), size) != size) {
      LOG_ERR("TXB", "Serialization failed: arena write (%u bytes)", static_cast<uint32_t>(size));
      return false;
    }
  }

  // Ruby text data
  for (size_t i = 0; i < numWords; i++) {
    serialization::writeString(file, (i < rubyTexts.size()) ? rubyTexts[i] : std::string());
  }

  // Style (alignment + margins/padding/indent)
  serialization::writePod(file, blockStyle.alignment);
  serialization::writePod(file, blockStyle.textAlignDefined);
  serialization::writePod(file, blockStyle.marginTop);
  serialization::writePod(file, blockStyle.marginBottom);
  serialization::writePod(file, blockStyle.marginLeft);
  serialization::writePod(file, blockStyle.marginRight);
  serialization::writePod(file, blockStyle.paddingTop);
  serialization::writePod(file, blockStyle.paddingBottom);
  serialization::writePod(file, blockStyle.paddingLeft);
  serialization::writePod(file, blockStyle.paddingRight);
  serialization::writePod(file, blockStyle.textIndent);
  serialization::writePod(file, blockStyle.textIndentDefined);
  serialization::writePod(file, blockStyle.isRtl);
  serialization::writePod(file, blockStyle.directionDefined);
  serialization::writePod(file, blockStyle.characterSpacing);
  serialization::writePod(file, blockStyle.fontPt);
  serialization::writePod(file, blockStyle.embeddedFamily);
  serialization::writePod(file, blockStyle.embeddedPt);
  serialization::writePod(file,
                          static_cast<uint8_t>((blockStyle.otherLang ? 1 : 0) | (blockStyle.reserveRuby ? 2 : 0) |
                                               (blockStyle.paragraphStart ? 4 : 0) | (blockStyle.langOther ? 8 : 0)));
  serialization::writePod(file, blockStyle.gridCell);

  if (hasInlineImages()) {
    serialization::writePod(file, static_cast<uint8_t>(inlineImages->size()));
    for (const auto& img : *inlineImages) {
      serialization::writePod(file, img.word);
      serialization::writePod(file, img.yOffset);
      if (!img.image->serialize(file)) return false;
    }
  }
  return true;
}

std::unique_ptr<TextBlock> TextBlock::deserialize(HalFile& file) {
  uint16_t wc;
  uint8_t hasFocus;
  uint16_t textBytes;
  serialization::readPod(file, wc);
  serialization::readPod(file, hasFocus);
  serialization::readPod(file, textBytes);

  // Sanity checks: cap the arena allocation and reject impossible geometry
  // (every word carries at least its NUL terminator).
  if (wc > 10000) {
    LOG_ERR("TXB", "Deserialization failed: word count %u exceeds maximum", wc);
    return nullptr;
  }
  if ((wc == 0 && textBytes != 0) || (wc > 0 && textBytes < wc)) {
    LOG_ERR("TXB", "Deserialization failed: bad text size %u for %u words", textBytes, wc);
    return nullptr;
  }

  std::unique_ptr<TextBlock> block(new (std::nothrow) TextBlock());
  if (!block) {
    LOG_ERR("TXB", "OOM: TextBlock");
    return nullptr;
  }
  block->numWords = wc;
  block->textBytes = textBytes;
  block->focusPresent = (hasFocus & 1) != 0;
  block->sizePresent = (hasFocus & 4) != 0;

  if (wc > 0) {
    const size_t size = arenaSize(wc, block->focusPresent, block->sizePresent, textBytes);
    block->arena = makeUniqueNoThrow<uint8_t[]>(size);
    if (!block->arena) {
      LOG_ERR("TXB", "OOM: arena %u bytes", static_cast<uint32_t>(size));
      return nullptr;
    }
    if (file.read(block->arena.get(), size) != size) {
      LOG_ERR("TXB", "Deserialization failed: arena read (%u bytes)", static_cast<uint32_t>(size));
      return nullptr;
    }
    block->bindArenaPointers();

    // Validate offsets before anything dereferences wordText(): offset 0 first,
    // strictly increasing, in bounds, and every word NUL-terminated (word i ends
    // at the byte before offset i+1; the last word at the last text byte).
    const uint16_t* textOff = block->textOffArr;
    const char* text = block->textArr;
    if (textOff[0] != 0 || text[textBytes - 1] != '\0') {
      LOG_ERR("TXB", "Deserialization failed: corrupt text layout");
      return nullptr;
    }
    for (uint16_t i = 1; i < wc; i++) {
      if (textOff[i] <= textOff[i - 1] || textOff[i] >= textBytes || text[textOff[i] - 1] != '\0') {
        LOG_ERR("TXB", "Deserialization failed: corrupt word offset %u", i);
        return nullptr;
      }
    }
  }

  // Ruby text data. Ruby is a CJK feature, so for nearly every book every entry here
  // is the empty string. Materializing the vector regardless costs wordCount * 24 bytes
  // (sizeof(std::string)) plus a heap block per line, held for as long as the page is
  // resident -- several KB of DRAM on a full page, none of it ever read. An empty
  // rubyTexts is already the "no ruby" representation: hasRuby() reports false and every
  // other reader is guarded by `i < rubyTexts.size()`, so allocate lazily and only once a
  // non-empty annotation actually shows up.
  //
  // `scratch` is reused across words: readString() resizes it to the incoming length and
  // overwrites every byte, so a moved-from value carries nothing into the next iteration.
  std::string scratch;
  for (uint16_t i = 0; i < wc; i++) {
    serialization::readString(file, scratch);
    if (scratch.empty()) continue;
    if (block->rubyTexts.empty()) {
      block->rubyTexts.resize(wc);
    }
    block->rubyTexts[i] = std::move(scratch);
  }

  // Style (alignment + margins/padding/indent)
  BlockStyle& blockStyle = block->blockStyle;
  serialization::readPod(file, blockStyle.alignment);
  serialization::readPod(file, blockStyle.textAlignDefined);
  serialization::readPod(file, blockStyle.marginTop);
  serialization::readPod(file, blockStyle.marginBottom);
  serialization::readPod(file, blockStyle.marginLeft);
  serialization::readPod(file, blockStyle.marginRight);
  serialization::readPod(file, blockStyle.paddingTop);
  serialization::readPod(file, blockStyle.paddingBottom);
  serialization::readPod(file, blockStyle.paddingLeft);
  serialization::readPod(file, blockStyle.paddingRight);
  serialization::readPod(file, blockStyle.textIndent);
  serialization::readPod(file, blockStyle.textIndentDefined);
  serialization::readPod(file, blockStyle.isRtl);
  serialization::readPod(file, blockStyle.directionDefined);
  serialization::readPod(file, blockStyle.characterSpacing);
  serialization::readPod(file, blockStyle.fontPt);
  // A built-in size, or one a vector reader font is loaded at (BookFontSizes); garbage is dropped.
  if (blockStyle.fontPt != 0 && BuiltinFontSizes::fontIdForPt(blockStyle.fontPt) == 0 &&
      (blockStyle.fontPt < BookFontSizes::MIN_VECTOR_PT || blockStyle.fontPt > BookFontSizes::MAX_VECTOR_PT)) {
    blockStyle.fontPt = 0;
  }
  serialization::readPod(file, blockStyle.embeddedFamily);
  serialization::readPod(file, blockStyle.embeddedPt);
  if (blockStyle.embeddedFamily == 0 || blockStyle.embeddedPt < EmbeddedFonts::MIN_PT ||
      blockStyle.embeddedPt > EmbeddedFonts::MAX_PT) {
    blockStyle.embeddedFamily = 0;
    blockStyle.embeddedPt = 0;
  }
  uint8_t otherLang = 0;
  serialization::readPod(file, otherLang);
  blockStyle.otherLang = (otherLang & 1) != 0;
  blockStyle.reserveRuby = (otherLang & 2) != 0;
  blockStyle.paragraphStart = (otherLang & 4) != 0;
  blockStyle.langOther = (otherLang & 8) != 0;
  serialization::readPod(file, blockStyle.gridCell);
  if ((blockStyle.gridCell & ~BlockStyle::GRID_ROW_BIT) > 8) blockStyle.gridCell = 0;

  if ((hasFocus & 2) != 0) {
    uint8_t count = 0;
    serialization::readPod(file, count);
    std::vector<InlineImage> images;
    images.reserve(count);
    for (uint8_t i = 0; i < count; i++) {
      InlineImage img{};
      serialization::readPod(file, img.word);
      serialization::readPod(file, img.yOffset);
      auto image = ImageBlock::deserialize(file);
      if (!image) {
        LOG_ERR("TXB", "Deserialization failed: inline image");
        return nullptr;
      }
      img.image = std::move(image);
      if (img.word < wc) images.push_back(std::move(img));
    }
    block->setInlineImages(std::move(images));
  }
  return block;
}

void TextBlock::setInlineImages(std::vector<InlineImage> images) {
  if (images.empty()) {
    inlineImages.reset();
    return;
  }
  inlineImages = makeUniqueNoThrow<std::vector<InlineImage>>(std::move(images));
  if (!inlineImages) LOG_ERR("TXB", "OOM: inline images");
}

void TextBlock::renderInlineImages(GfxRenderer& renderer, const int x, const int y, const bool placeholders) const {
  if (!hasInlineImages()) return;
  for (const auto& img : *inlineImages) {
    const int ix = x + xposArr[img.word];
    const int iy = y + img.yOffset;
    if (placeholders) {
      img.image->renderPlaceholder(renderer, ix, iy);
    } else {
      img.image->render(renderer, ix, iy);
    }
  }
}

bool TextBlock::inlineImagesNeedDecode(const GfxRenderer& renderer) const {
  if (!hasInlineImages()) return false;
  for (const auto& img : *inlineImages) {
    if (img.image->needsDecode(renderer)) return true;
  }
  return false;
}
