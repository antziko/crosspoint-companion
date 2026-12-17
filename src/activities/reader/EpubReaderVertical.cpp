// Vertical (tategaki) reading for EpubReaderActivity, on matcha-reader's VerticalSection engine.
// Function names follow matcha's EpubReaderActivity so its fixes can be carried across by name;
// the bodies are written against this reader (see docs/matcha-sync.md).
#include <BoardConfig.h>
#include <Epub/PageTextExtractor.h>
#include <Epub/blocks/ImageBlock.h>
#include <Epub/blocks/VerticalTextBlock.h>
#include <FontCacheManager.h>
#include <GfxRenderer.h>
#include <HalMemory.h>
#include <I18n.h>
#include <Logging.h>
#include <Memory.h>
#include <SdDebugLog.h>
#include <TrustedTime.h>
#include <Utf8.h>

#include <algorithm>
#include <limits>

#include "BookmarkStore.h"
#include "CrossPointSettings.h"
#include "DictionaryWordSelectActivity.h"
#include "EpubReaderActivity.h"
#include "ReaderUtils.h"
#include "VerticalPageMarks.h"
#include "VerticalWordTokens.h"
#include "WordSelectionScan.h"
#include "components/UIScale.h"
#include "components/UITheme.h"
#include "util/FlashcardDeck.h"

namespace {
// One build slice: long enough to lay out a few pages, short enough that a press is answered.
constexpr uint32_t kVerticalSliceMs = 30;
// The prewarm's page string and page-slot claims are plain allocations; below these the page
// draws on demand instead. The build-phase floor is higher: an OOM there drops layout glyphs.
constexpr uint32_t kPrewarmMinAllocRead = 12 * 1024;
constexpr uint32_t kPrewarmMinAllocBuild = 20 * 1024;

// The 1-bit image panels, shared with the horizontal path and the image viewer.
using ReaderUtils::oneBitImagePanel;

// matcha's column-gap table has three steps (tight, normal, wide); ours has seven line spacings.
uint8_t verticalLineSpacingLevel(const uint8_t lineSpacing) {
  if (lineSpacing <= CrossPointSettings::LINE_SPACING_110) return 0;
  if (lineSpacing <= CrossPointSettings::LINE_SPACING_130) return 1;
  return 2;
}

void readerTextOrigin(const GfxRenderer& renderer, int& top, int& left) {
  int right, bottom;
  renderer.getOrientedViewableTRBL(&top, &right, &bottom, &left);
  top += SETTINGS.getReaderVerticalMargin() + UITheme::getReaderStatusBarHeight(ReaderStatusBarPosition::Top);
  left += SETTINGS.getReaderScreenMargin();
}

// A vertical page's text as the reader sees it, furigana left out: PageTextExtractor inlines each
// ruby reading after its base (壊こわされ), which is right for the prewarm and wrong for a word
// looked up across the page edge. Paragraphs end in '\n'.
std::string verticalPageTextNoRuby(const VerticalPage& page) {
  std::string text;
  text.reserve(page.glyphs.size() * 3);
  uint32_t prevParagraph = UINT32_MAX;
  for (const auto& g : page.glyphs) {
    if (g.paragraphIndex != prevParagraph) {
      if (prevParagraph != UINT32_MAX) text.push_back('\n');
      prevParagraph = g.paragraphIndex;
    }
    if (g.renderKind == VerticalGlyph::RotatedRun || g.renderKind == VerticalGlyph::UprightRun) {
      text += page.glyphTextStr(g);  // the run's own text (tate-chu-yoko), not a reading
      continue;
    }
    if (g.codepoint == 0 || VerticalParsedText::isImageMarker(g.codepoint)) continue;
    char buf[4];
    text.append(buf, static_cast<size_t>(utf8EncodeCodepoint(g.codepoint, buf)));
  }
  return text;
}
}  // namespace

int EpubReaderActivity::pageIndex() const {
  if (verticalSection) return verticalSection->currentPage;
  if (section) return section->currentPage;
  return nextPageNumber;
}

int EpubReaderActivity::pageTotal() const {
  if (verticalSection) return verticalSection->pageCount;
  if (section) return section->estimatedTotalPages();
  return cachedChapterTotalPageCount;
}

bool EpubReaderActivity::currentPageShowsOffset(const uint32_t offset) const {
  const int page = pageIndex();
  const int count = verticalSection ? verticalSection->pageCount : section->pageCount;
  const auto startOf = [this](const int p) -> std::optional<uint32_t> {
    if (verticalSection) return verticalSection->getVisibleTextOffsetForPage(p);
    return section->getVisibleTextOffsetForPage(static_cast<uint16_t>(p));
  };
  if (page < 0 || page >= count) return false;
  const auto start = startOf(page);
  if (!start || *start > offset) return false;
  if (page + 1 < count) {
    const auto next = startOf(page + 1);
    return next && *next > offset;
  }
  // The last page laid out so far holds everything after its start only once the layout is whole.
  return verticalSection ? !verticalSection->isBuilding() : !section->isBuilding() && !section->isPartial();
}

void EpubReaderActivity::rememberPositionForReflow() {
  if (!hasPage()) return;
  rememberCurrentContentOffset();
  // Each layout saves the start of its page, and a bigger page starts earlier: rotating there and
  // back would land pages before where the reader was. While the page still shows the previous
  // reflow's anchor (no turn since), carry that anchor instead.
  const uint32_t pageStart = cachedVisibleTextOffset.value_or(0);
  const bool carried = cachedVisibleTextOffset && reflowAnchor_ && reflowAnchorSpine_ == currentSpineIndex &&
                       currentPageShowsOffset(*reflowAnchor_);
  if (carried) cachedVisibleTextOffset = reflowAnchor_;
  SdDebugLog::log("ERS", "reflow spine=%d page=%d start=%u anchor=%u carried=%d", currentSpineIndex, pageIndex() + 1,
                  (unsigned)pageStart, (unsigned)cachedVisibleTextOffset.value_or(0), carried ? 1 : 0);
  reflowAnchor_ = cachedVisibleTextOffset;
  reflowAnchorSpine_ = currentSpineIndex;
  cachedSpineIndex = currentSpineIndex;
  cachedChapterTotalPageCount = section ? section->pageCount : verticalSection->pageCount;
  nextPageNumber = pageIndex();
}

bool EpubReaderActivity::readsRightToLeft() const {
  return verticalSection || (epub && ReaderUtils::isRtlBookLanguage(epub->getLanguage()));
}

bool EpubReaderActivity::readerFontCoversScript() const {
  const int fontId = SETTINGS.getReaderFontId();
  int left, width, top, height;
  return renderer.getGlyphMetrics(fontId, cjk::probeCodepoint(bookScript_), EpdFontFamily::REGULAR, &left, &width, &top,
                                  &height);
}

bool EpubReaderActivity::useVerticalText() const {
  if (!epub || !cjkPrefs.verticalOn(bookScript_, epub->pageProgressionRtl())) return false;
  // The vertical engine draws glyphs straight from the reader font, with no per-string fallback:
  // a Latin font would leave the page blank, so such a book stays horizontal.
  return readerFontCoversScript();
}

ReaderRenderSpec EpubReaderActivity::verticalSpec(const uint16_t viewportWidth, const uint16_t viewportHeight,
                                                  const int marginRight) const {
  ReaderRenderSpec spec = readerSpec(viewportWidth, viewportHeight);
  const auto& ov = SETTINGS.getReaderOverride();
  spec.lineSpacingLevel = verticalLineSpacingLevel(ov.active ? ov.lineSpacing : SETTINGS.lineSpacing);
  // The layout gives the first column's ruby only what the margin lacks, so with furigana on
  // it runs to the screen edge. Report no margin: the whole ruby gutter then sits inside the
  // text area and the reader's margin stays clear beyond it.
  spec.rightMarginPx = spec.furiganaEnabled ? 0 : static_cast<uint16_t>(std::max(0, marginRight));
  return spec;
}

void EpubReaderActivity::verticalStyleTexts(const VerticalPage& vpage, std::string (&texts)[4]) {
  // Only the styles present. Each style gets only its own glyphs: a two-glyph bold heading warmed
  // with the whole page text costs as much as the body. Ruby always draws in the regular style,
  // so the readings over other-style bases go to the regular text too.
  uint8_t styleMask = 0;
  for (const auto& g : vpage.glyphs) styleMask |= static_cast<uint8_t>(1u << (g.style & 0x03));
  if (styleMask == 0) styleMask = 1u << EpdFontFamily::REGULAR;
  std::string otherRuby;
  for (const auto& g : vpage.glyphs) {
    if ((g.style & 0x03) == EpdFontFamily::REGULAR || g.codepoint == 0 || g.renderKind == VerticalGlyph::RotatedRun ||
        g.renderKind == VerticalGlyph::UprightRun) {
      continue;
    }
    otherRuby += vpage.glyphTextStr(g);
  }
  if (!otherRuby.empty()) styleMask |= 1u << EpdFontFamily::REGULAR;
  for (uint8_t style = 0; style < 4; style++) {
    texts[style].clear();
    if (!(styleMask & (1u << style))) continue;
    texts[style] = PageTextExtractor::fromVerticalPage(vpage, style);
    if (style == EpdFontFamily::REGULAR) texts[style] += otherRuby;
  }
}

bool EpubReaderActivity::prewarmVerticalPageGlyphs(const VerticalPage& vpage) {
  // Bulk-load every glyph the page needs before drawing: otherwise each uncached kanji is its
  // own SD round-trip. clearCache() first: a prewarm claims a page slot and never frees it.
  auto* fcm = renderer.getFontCacheManager();
  const uint32_t floorBytes =
      verticalSection && verticalSection->isBuilding() ? kPrewarmMinAllocBuild : kPrewarmMinAllocRead;
  if (!fcm || ESP.getMaxAllocHeap() < floorBytes) return false;
  prewarmedVPage_ = -1;
  fcm->clearCache();
  std::string texts[4];
  verticalStyleTexts(vpage, texts);
  for (uint8_t style = 0; style < 4; style++) {
    if (texts[style].empty()) continue;
    fcm->prewarmCache(SETTINGS.getReaderFontId(), texts[style].c_str(), static_cast<uint8_t>(1u << style));
  }
  return true;
}

void EpubReaderActivity::renderVerticalPageBody(const VerticalPage& vpage, const bool glyphsAlreadyWarm,
                                                const bool imagesOnly, const bool marks) {
  if (!imagesOnly && !glyphsAlreadyWarm && prewarmVerticalPageGlyphs(vpage) && verticalSection) {
    prewarmedVPage_ = verticalSection->currentPage;
  }
  int marginTop, marginLeft;
  readerTextOrigin(renderer, marginTop, marginLeft);
  if (vpage.isImagePage()) {
    int iw = vpage.imageWidth;
    int ih = vpage.imageHeight;
    // Only an image too wide to sit among the columns gets its own page, so it fills the page the
    // way a large image fills the width on a horizontal page.
    ImageBlock::fillWithin(buildViewportWidth, buildViewportHeight, iw, ih);
    ImageBlock block(vpage.imagePath, vpage.imageSrcPath, static_cast<int16_t>(iw), static_cast<int16_t>(ih));
    block.render(renderer, marginLeft + (buildViewportWidth - iw) / 2, marginTop + (buildViewportHeight - ih) / 2);
    return;
  }
  VerticalTextBlock block(vpage);
  if (imagesOnly) {
    block.renderImages(renderer, marginLeft, marginTop);
    return;
  }
  const int fontId = SETTINGS.getReaderFontId();
  if (useFurigana()) {
    // Ruby in the body font: its SUP style draws at 50%, matching the half-em gap the layout keeps.
    // It ends by the text area's foot, so a column's last annotation stays off the status bar.
    block.render(renderer, fontId, fontId, marginLeft, marginTop, true, marginTop + buildViewportHeight);
  } else {
    block.render(renderer, fontId, marginLeft, marginTop, true);
  }
  if (marks) drawVerticalMarks(vpage, marginLeft, marginTop);
}

bool EpubReaderActivity::verticalLookupMarkAt(const int x, const int y, LookupMarks::Mark& out) {
  if (!verticalSection || verticalSection->pageCount <= 0) return false;
  int marginTop, marginLeft;
  readerTextOrigin(renderer, marginTop, marginLeft);
  const int fontId = SETTINGS.getReaderFontId();
  // getPage() hands out the section's single page slot, which the render task also reads.
  RenderLock lock(*this);
  const VerticalPage* vpage = verticalSection->getPage();
  if (!vpage) return false;
  return VerticalPageMarks::lookupMarkAt(renderer, *vpage, fontId, marginLeft, marginTop,
                                         verticalCellPx(renderer, fontId), currentChapterHash(),
                                         verticalSection->currentPage + 1, verticalSection->pageCount, x, y, out);
}

// Quotes of this chapter whose text is on this page. A quote saved here carries the exact chapter
// offset of its first character; one saved on a horizontal page carries its page's first offset
// (or none) and is found by its opening words, near where it was saved. hi may run past the page.
int EpubReaderActivity::collectVerticalPageHighlights(const VerticalPage& vpage, const int marginLeft,
                                                      const int marginTop, SelectPageHighlight* out,
                                                      const int cap) const {
  if (!verticalSection || verticalSection->pageCount <= 0 ||
      SETTINGS.quoteHighlightStyle == CrossPointSettings::QUOTE_STYLE_OFF) {
    return 0;
  }
  constexpr int kRelocatePages = 3;
  const int fontId = SETTINGS.getReaderFontId();
  const int cellPx = verticalCellPx(renderer, fontId);
  const int page = verticalSection->currentPage;
  const int pageCount = verticalSection->pageCount;
  const auto& bms = BOOKMARKS.getBookmarks();
  int n = 0;
  for (size_t bi = 0; bi < bms.size() && bi <= UINT8_MAX && n < cap; bi++) {
    const auto& b = bms[bi];
    if (!b.quote || b.spineIndex != static_cast<uint16_t>(currentSpineIndex)) continue;
    bool candidate = false;
    if (b.visibleTextOffset != 0) {
      const auto at = verticalSection->getPageForVisibleTextOffset(b.visibleTextOffset, true);
      candidate = at.has_value() && (*at == page || *at + 1 == page);
    } else {
      const float saved = b.progress * static_cast<float>(pageCount);
      candidate = saved > page - kRelocatePages - 1 && saved < page + kRelocatePages + 1;
    }
    if (!candidate) continue;
    uint16_t start = 0;
    if (!VerticalPageMarks::tokenAtOffset(renderer, vpage, fontId, marginLeft, marginTop, cellPx, b.visibleTextOffset,
                                          b.snippet, start) &&
        !VerticalPageMarks::findSnippet(renderer, vpage, fontId, marginLeft, marginTop, cellPx, b.snippet, start)) {
      continue;
    }
    const int words = std::abs(static_cast<int>(b.endWord) - static_cast<int>(b.startWord));
    SelectPageHighlight h;
    h.lo = start;
    h.hi = static_cast<uint16_t>(std::min(start + words, 0xFFFF));
    h.bmIndex = static_cast<uint8_t>(bi);
    out[n++] = h;
  }
  return n;
}

void EpubReaderActivity::drawVerticalMarks(const VerticalPage& vpage, const int marginLeft, const int marginTop) {
  quoteOnThisPaint_ = false;
  if (!verticalSection || verticalSection->pageCount <= 0) return;
  const int fontId = SETTINGS.getReaderFontId();
  const int cellPx = verticalCellPx(renderer, fontId);
  const int page = verticalSection->currentPage;
  const int pageCount = verticalSection->pageCount;
  if (cardWordBox_.active) {
    if (cardWordBox_.spine == currentSpineIndex && cardWordBox_.page == page) {
      VerticalPageMarks::drawWordBox(renderer, vpage, fontId, marginLeft, marginTop, cellPx, cardWordBox_.mark);
    } else {
      cardWordBox_.active = false;
    }
  }

  constexpr size_t kMaxQuotes = 6;
  SelectPageHighlight found[kMaxQuotes];
  const int foundCount = collectVerticalPageHighlights(vpage, marginLeft, marginTop, found, kMaxQuotes);
  VerticalPageMarks::QuoteRange quotes[kMaxQuotes];
  size_t quoteCount = 0;
  for (int i = 0; i < foundCount; i++) quotes[quoteCount++] = {found[i].lo, found[i].hi};
  quoteOnThisPaint_ = quoteCount > 0;
  VerticalPageMarks::draw(renderer, vpage, fontId, marginLeft, marginTop, cellPx, currentChapterHash(), page + 1,
                          pageCount, quotes, quoteCount);
}

void EpubReaderActivity::presentVerticalPage(const VerticalPage& vpage, const bool glyphsWarm) {
  struct PxcSlotGuard {
    ~PxcSlotGuard() { ImageBlock::releaseRenderCache(); }
  } pxcSlotGuard;

  renderer.setImageDitherMode(SETTINGS.imageDither);
  renderer.setImageToneGamma(static_cast<uint8_t>(SETTINGS.imageToneGammaX100()));
  const uint8_t aaMode = SETTINGS.getReaderTextAntiAliasing();
  const bool bwImages = SETTINGS.imageRendering == CrossPointSettings::IMAGES_DISPLAY_BW;
  const bool absoluteImagePage =
      ReaderUtils::absoluteGrayImagePage(renderer, vpage.isImagePage() || VerticalTextBlock(vpage).hasImages());
  renderer.setOneBitImages(!absoluteImagePage &&
                           (oneBitImagePanel(renderer) || aaMode == CrossPointSettings::TEXT_AA_OFF || bwImages));
  renderer.setTextAntiAlias(aaMode == CrossPointSettings::TEXT_AA_ANTIALIASED);

  const bool hasImages = vpage.isImagePage() || VerticalTextBlock(vpage).hasImages();
  const bool grayImages = hasImages && !renderer.oneBitImages();
  const bool doGray = aaMode == CrossPointSettings::TEXT_AA_ANTIALIASED || grayImages;
  // Antialiased: the text contributes gray too. Otherwise the planes only carry the images.
  const bool grayImagesOnly = aaMode != CrossPointSettings::TEXT_AA_ANTIALIASED;
  lastPageHadImages = hasImages;
  lastPageUsedGrayscale = false;

  renderer.clearScreen();
  renderVerticalPageBody(vpage, glyphsWarm);
  renderStatusBar();

  if (absoluteImagePage) {
    // The 4-gray image waveform, as on a horizontal page (renderContents): the planes carry the
    // whole screen, text, marks and status bar included.
    const unsigned long start = millis();
    const bool painted = renderer.displayGrayscaleBase(renderer.imageGrayMode());
    if (painted) {
      for (const auto plane : {GfxRenderer::GRAYSCALE_LSB, GfxRenderer::GRAYSCALE_MSB}) {
        renderer.clearScreen(0xFF);
        renderer.setRenderMode(plane);
        renderVerticalPageBody(vpage, /*glyphsAlreadyWarm=*/true);
        renderStatusBar();
        if (plane == GfxRenderer::GRAYSCALE_LSB) {
          renderer.copyGrayscaleLsbBuffers();
        } else {
          renderer.copyGrayscaleMsbBuffers();
        }
      }
      renderer.displayGrayBuffer();
      renderer.setRenderMode(GfxRenderer::BW);
      // Later overlays (menus, word select) draw over the B/W page, not the last plane.
      renderer.clearScreen();
      renderVerticalPageBody(vpage, /*glyphsAlreadyWarm=*/true);
      renderStatusBar();
    } else {
      renderer.displayBuffer(HalDisplay::HALF_REFRESH);
    }
    // The next page takes a clean pass to clear the picture's gray charge.
    pagesUntilFullRefresh = CrossPointSettings::REFRESH_COUNTDOWN_FORCE_FULL;
    statsCheckpointPending = true;
    lastPageUsedGrayscale = painted;
    SdDebugLog::log("ERS", "vertical image page gray=absolute ok=%d night=%d ms=%lu", painted ? 1 : 0,
                    renderer.isInverted() ? 1 : 0, millis() - start);
    return;
  }

  if (grayImages) {
    // A HALF base sets the particles too firmly for the gray planes that follow (see renderContents).
    renderer.displayBuffer(HalDisplay::FAST_REFRESH);
  } else {
    // Top bit: a vertical page is never the same frame as the horizontal page of that number.
    cleanRefreshForNightQuotes(0x80000000u | (static_cast<uint32_t>(currentSpineIndex) << 16) |
                               static_cast<uint16_t>(verticalSection ? verticalSection->currentPage : 0));
    // A gloss page turn on a text page: word-select pushes this frame with its box.
    if (!hasImages && deferPageToWordSelect()) return;
    if (pagesUntilFullRefresh <= 1) statsCheckpointPending = true;
    ReaderUtils::displayWithRefreshCycle(renderer, pagesUntilFullRefresh, /*async=*/false,
                                         /*grayscaleFollows=*/doGray && renderer.supportsStripGrayscale());
  }
  // Gray or halftone image charge needs the next page's HALF cleanup.
  if (hasImages) pagesUntilFullRefresh = CrossPointSettings::REFRESH_COUNTDOWN_FORCE_FULL;
  if (!doGray) return;

  lastPageUsedGrayscale = true;
  // Marks are black-and-white only, as on a horizontal page.
  struct PlaneCtx {
    EpubReaderActivity* self;
    const VerticalPage* vpage;
    bool imagesOnly;
  } planeCtx{this, &vpage, grayImagesOnly};
  if (!ReaderUtils::paintGrayPlanes(
          renderer,
          [](void* ctx) {
            const auto* c = static_cast<PlaneCtx*>(ctx);
            c->self->renderVerticalPageBody(*c->vpage, /*glyphsAlreadyWarm=*/true, c->imagesOnly, /*marks=*/false);
          },
          &planeCtx, /*textOnly=*/!hasImages)) {
    LOG_ERR("ERS", "Vertical page stays B/W: no memory for the gray planes");
  }
}

void EpubReaderActivity::earlyRenderVerticalPageThunk(void* ctx, const VerticalPage& page, const int pageIndex) {
  static_cast<EpubReaderActivity*>(ctx)->earlyRenderVerticalPage(page, pageIndex);
}

void EpubReaderActivity::earlyRenderVerticalPage(const VerticalPage& page, const int pageIndex) {
  // The build lends the framebuffer to its inflate while extracting the chapter; drawing then
  // would scribble on those bytes. Layout runs with the framebuffer back, which is when the
  // target page normally lands.
  if (!renderer.hasFrameBuffer()) return;
  const auto start = millis();
  if (verticalSection) verticalSection->currentPage = pageIndex;
  renderer.clearScreen();
  renderVerticalPageBody(page);
  renderStatusBar();
  ReaderUtils::displayWithRefreshCycle(renderer, pagesUntilFullRefresh);
  earlyPageShown_ = true;
  // The build resumes the moment this returns and needs its headroom back.
  if (auto* fcm = renderer.getFontCacheManager()) fcm->releaseCache();
  ImageBlock::releaseRenderCache();
  prewarmedVPage_ = -1;
  LOG_DBG("ERS", "Early render of vertical page %d in %lums", pageIndex, millis() - start);
}

void EpubReaderActivity::tickVerticalBuild() {
  if (!verticalSection || !verticalSection->isBuilding()) return;
  const uint32_t loansBefore = renderer.frameBufferLoanCount();
  const VerticalSection::BuildStep step = verticalSection->buildSomeMore(kVerticalSliceMs);
  // A slice that lent the framebuffer hands it back blank while the panel still shows the page.
  if (renderer.frameBufferLoanCount() != loansBefore) pageBufferStale = true;
  if (step == VerticalSection::BuildStep::InProgress) return;
  if (step == VerticalSection::BuildStep::Failed) {
    LOG_ERR("ERS", "Background vertical build failed");
    failedVerticalSpineIndex = currentSpineIndex;
    verticalSection.reset();
    requestUpdate();
    return;
  }
  if (rebuildVerticalAfterLostText()) return;
  // The page on screen is the truth now; render() redraws it against the final page count.
  verticalBuildFinished_ = true;
  requestUpdate();
}

// A flashcard's Go to page: from the chapter fraction it landed on, the nearest page printing the
// card's word (seekSavedTextNearCurrentPage's word search, for a vertical page). One SD read per
// page tried, only on a deliberate jump.
bool EpubReaderActivity::seekCardWordVertical() {
  const std::string card = std::move(pendingSeekCard_);
  pendingSeekCard_.clear();
  const int count = verticalSection->pageCount;
  const int landed = verticalSection->currentPage;
  int marginTop, marginLeft;
  readerTextOrigin(renderer, marginTop, marginLeft);
  const int fontId = SETTINGS.getReaderFontId();
  const int cellPx = verticalCellPx(renderer, fontId);
  const int reach = std::max(landed, count - 1 - landed);
  int found = -1;
  for (int i = 0; i <= 2 * reach && found < 0; i++) {
    const int p = landed + ((i % 2) ? (i + 1) / 2 : -(i / 2));  // landed, +1, -1, +2, -2, ...
    if (p < 0 || p >= count) continue;
    const VerticalPage* vpage = verticalSection->getPage(p);
    if (vpage &&
        VerticalPageMarks::pageHasWord(renderer, *vpage, fontId, marginLeft, marginTop, cellPx, pendingSeekMark_)) {
      found = p;
    }
  }
  if (found < 0) {
    SdDebugLog::log("ERS", "card seek (vertical) spine=%d word=\"%.32s\" landed=%d/%d not found", currentSpineIndex,
                    card.c_str(), landed + 1, count);
    return false;
  }
  verticalSection->currentPage = found;
  cardWordBox_ = {true, currentSpineIndex, found, pendingSeekMark_};
  const bool repaged = FlashcardDeck::setPlacePage(epub->getCachePath(), card, pendingSeekPlace_, found + 1, count);
  if (repaged) reloadLookupMarks();
  SdDebugLog::log("ERS", "card seek (vertical) spine=%d word=\"%.32s\" landed=%d found=%d/%d repaged=%d",
                  currentSpineIndex, card.c_str(), landed + 1, found + 1, count, repaged ? 1 : 0);
  return true;
}

bool EpubReaderActivity::rebuildVerticalAfterLostText() {
  if (!verticalSection || !verticalSection->lostTextNeedsRebuild()) return false;
  // The retry is a whole-chapter build (the remembered offset needs it), so no page is drawn
  // between its slices and the font and image caches stay released throughout.
  rememberPositionForReflow();
  verticalSection.reset();
  if (auto* fcm = renderer.getFontCacheManager()) fcm->releaseCache();
  ImageBlock::releaseRenderCache();
  prewarmedVPage_ = -1;
  SdDebugLog::log("ERS", "vertical spine=%d lost text on low heap; rebuilding now free=%u largest=%u",
                  currentSpineIndex, ESP.getFreeHeap(), ESP.getMaxAllocHeap());
  requestUpdate();
  return true;
}

void EpubReaderActivity::renderVertical(const int marginRight, const uint16_t viewportWidth,
                                        const uint16_t viewportHeight) {
  const auto showError = [this](const StrId message) {
    renderer.clearScreen();
    renderer.drawCenteredText(uiScaleSpec().titleFontId, 300, I18N.get(message), true, EpdFontFamily::BOLD);
    renderer.displayBuffer();
    automaticPageTurnActive = false;
  };

  if (failedVerticalSpineIndex == currentSpineIndex) {
    // Already failed this session (usually a transient low heap): don't rebuild every frame.
    showError(StrId::STR_PAGE_LOAD_ERROR);
    return;
  }

  // Columns run to the very bottom of the text area, where a horizontal page ends on a line's
  // descent: keep a quarter line clear above the status bar.
  const int bottomGap = renderer.getLineHeight(SETTINGS.getReaderFontId()) / 4;
  const uint16_t columnHeight = static_cast<uint16_t>(std::max(1, static_cast<int>(viewportHeight) - bottomGap));
  const ReaderRenderSpec spec = verticalSpec(viewportWidth, columnHeight, marginRight);
  const bool finishedInLoop = verticalBuildFinished_ && verticalSection && !verticalSection->isBuilding();
  verticalBuildFinished_ = false;
  if (!verticalSection || finishedInLoop) {
    bool builtNow = finishedInLoop;
    if (!verticalSection) {
      LOG_DBG("ERS", "Loading vertical section, index: %d", currentSpineIndex);
      prewarmedVPage_ = -1;
      earlyPageShown_ = false;
      verticalSection = makeUniqueNoThrow<VerticalSection>(epub, currentSpineIndex, renderer);
      if (!verticalSection) {
        LOG_ERR("ERS", "OOM: VerticalSection");
        failedVerticalSpineIndex = currentSpineIndex;
        showError(StrId::STR_PAGE_LOAD_ERROR);
        return;
      }
      currentPageLinks.clear();  // vertical sections collect no links
      if (!verticalSection->loadSectionFile(spec, /*retryDegraded=*/true)) {
        LOG_DBG("ERS", "Vertical cache not found, building...");
        drawIndexingPopup();
        // The build is the reader's heaviest step; the glyph and image caches are dead weight until
        // it ends.
        if (auto* fcm = renderer.getFontCacheManager()) fcm->releaseCache();
        ImageBlock::releaseRenderCache();
        // Show the reader's page the moment it is laid out, then finish the chapter between
        // frames (tickVerticalBuild). Positions that need the finished chapter -- a percent jump,
        // an anchor, a saved content offset -- wait for the whole build instead.
        const bool needsWholeChapter = pendingPercentJump || !pendingAnchor.empty() || pendingVisibleOffset != 0 ||
                                       (cachedVisibleTextOffset.has_value() && cachedSpineIndex == currentSpineIndex);
        if (!needsWholeChapter) {
          const int target = pendingPageJump.has_value() ? *pendingPageJump : std::max(0, nextPageNumber);
          verticalSection->setEarlyRenderHook(this, &EpubReaderActivity::earlyRenderVerticalPageThunk, target);
        }
        VerticalSection::BuildStep step = verticalSection->startBuild(spec) ? VerticalSection::BuildStep::InProgress
                                                                            : VerticalSection::BuildStep::Failed;
        while (step == VerticalSection::BuildStep::InProgress && !earlyPageShown_) {
          step = verticalSection->buildSomeMore(kVerticalSliceMs);
        }
        if (step == VerticalSection::BuildStep::InProgress) {
          LOG_DBG("ERS", "Vertical page shown; laying out the rest of chapter %d between frames", currentSpineIndex);
          pendingPageJump.reset();
          nextPageNumber = verticalSection->currentPage;
          return;
        }
        if (step == VerticalSection::BuildStep::Failed) {
          LOG_ERR("ERS", "Failed to build vertical section");
          failedVerticalSpineIndex = currentSpineIndex;
          verticalSection.reset();
          showError(StrId::STR_PAGE_LOAD_ERROR);
          return;
        }
        if (rebuildVerticalAfterLostText()) return;
        builtNow = true;
      }
    }

    if (builtNow && earlyPageShown_) {
      // The early page and any turns made during the build already name a page of THIS layout.
      pendingPageJump.reset();
    } else {
      int page = pendingPageJump.has_value() ? *pendingPageJump : nextPageNumber;
      pendingPageJump.reset();
      const int count = verticalSection->pageCount;
      if (!pendingAnchor.empty()) {
        if (const auto anchored = verticalSection->getPageForAnchor(pendingAnchor)) page = *anchored;
      } else if (pendingVisibleOffset != 0) {
        if (const auto p = verticalSection->getPageForVisibleTextOffset(pendingVisibleOffset, true)) page = *p;
      } else if (pendingPercentJump && count > 0) {
        // Ahead of the resume offset below, as on a horizontal page: a jump within the chapter
        // being read would otherwise land back where reading left off.
        page = static_cast<int>(pendingSpineProgress * static_cast<float>(count));
      } else if (cachedVisibleTextOffset.has_value() && cachedSpineIndex == currentSpineIndex) {
        if (const auto p =
                verticalSection->getPageForVisibleTextOffset(*cachedVisibleTextOffset, /*preferFirstAtOffset=*/true))
          page = *p;
      }
      verticalSection->currentPage = count > 0 ? std::clamp(page, 0, count - 1) : 0;
      if (pendingSeekWord_ && count > 0) {
        const std::string card = pendingSeekCard_;
        if (!seekCardWordVertical() && cardSeekNextSpine(card)) {
          resetSections();
          requestUpdate();
          return;
        }
      }
    }
    earlyPageShown_ = false;
    pendingAnchor.clear();
    pendingVisibleOffset = 0;
    pendingParagraphAnchor = UINT16_MAX;
    pendingPercentJump = false;
    pendingSeekSnippet_.clear();
    pendingSeekWord_ = false;
    cachedVisibleTextOffset.reset();
    cachedChapterTotalPageCount = 0;
  }

  // A turn past the pages built so far: lay out until it exists.
  while (verticalSection->isBuilding() && verticalSection->currentPage >= verticalSection->pageCount) {
    const auto step = verticalSection->buildSomeMore(kVerticalSliceMs);
    if (step == VerticalSection::BuildStep::Failed) {
      failedVerticalSpineIndex = currentSpineIndex;
      verticalSection.reset();
      showError(StrId::STR_PAGE_LOAD_ERROR);
      return;
    }
    if (step == VerticalSection::BuildStep::Done) break;
  }

  if (verticalSection->pageCount == 0) {
    showError(StrId::STR_EMPTY_CHAPTER);
    return;
  }
  verticalSection->currentPage = std::clamp(verticalSection->currentPage, 0, verticalSection->pageCount - 1);

  const bool stillBuilding = verticalSection->isBuilding();
  if (stillBuilding) verticalSection->notePageDrawnBetweenSlices();
  const VerticalPage* vpage = verticalSection->getPage();
  if (!vpage) {
    automaticPageTurnActive = false;
    if (verticalSection->lastReadHeapRefused()) {
      // Low heap, not corruption: the cache is valid. Reclaim font memory and retry.
      LOG_ERR("ERS", "Vertical page read refused on low heap; retrying");
      if (auto* fcm = renderer.getFontCacheManager()) fcm->releaseCache();
      prewarmedVPage_ = -1;
      requestUpdate();
      return;
    }
    LOG_ERR("ERS", "Failed to read vertical page; clearing its cache");
    verticalSection->clearCache();
    verticalSection.reset();
    requestUpdate();
    return;
  }

  const auto start = millis();
  presentVerticalPage(*vpage, prewarmedVPage_ == verticalSection->currentPage);
  LOG_DBG("ERS", "Rendered vertical page %d in %lums", verticalSection->currentPage, millis() - start);
  if (stillBuilding) {
    // Drawn between two build slices: hand the build its headroom back.
    if (auto* fcm = renderer.getFontCacheManager()) fcm->releaseCache();
    ImageBlock::releaseRenderCache();
    verticalSection->releasePageCache();
    prewarmedVPage_ = -1;
  }
  lastRenderCompleteMs = millis();
  openBookRecord.markPageRendered();
  readerSession.onRenderComplete(lastRenderCompleteMs, trustedtime::trustedNow(), getProgressBasisPoints());
  finishPageRender(viewportWidth, viewportHeight);
}

void EpubReaderActivity::paintVerticalPageThunk(void* ctx) {
  auto* self = static_cast<EpubReaderActivity*>(ctx);
  // The reader sits under the word-select screen with its section alive; nothing else reads the
  // section's page slot while that screen renders.
  if (const VerticalPage* page = self->verticalSection ? self->verticalSection->getPage() : nullptr) {
    self->renderVerticalPageBody(*page);
  }
}

bool EpubReaderActivity::finishVerticalBuildNow() {
  if (!verticalSection || !verticalSection->isBuilding()) return true;
  RenderLock lock(*this);
  if (!verticalSection || !verticalSection->isBuilding()) return true;
  drawIndexingPopup();
  VerticalSection::BuildStep step = VerticalSection::BuildStep::InProgress;
  while (step == VerticalSection::BuildStep::InProgress) step = verticalSection->buildSomeMore(kVerticalSliceMs);
  if (step == VerticalSection::BuildStep::Failed) {
    LOG_ERR("ERS", "Vertical build failed while finishing for word select");
    failedVerticalSpineIndex = currentSpineIndex;
    verticalSection.reset();
    requestUpdate();
    return false;
  }
  if (rebuildVerticalAfterLostText()) return false;
  verticalBuildFinished_ = true;
  return true;
}

void EpubReaderActivity::openVerticalWordSelect(bool framebufferContainsPage, const int pointX, const int pointY,
                                                const bool highlight, const bool phrase, const bool select) {
  // The background layout holds ~40KB that the whole-word scan needs, and cannot pause the way the
  // horizontal build does: finish it first (a one-time wait behind the indexing popup).
  if (verticalSection && verticalSection->isBuilding()) {
    if (!finishVerticalBuildNow()) return;
    framebufferContainsPage = false;  // the popup is on screen now
  }
  const auto mode = highlight ? DictionaryWordSelectActivity::Mode::HighlightRange
                    : select  ? DictionaryWordSelectActivity::Mode::Select
                              : DictionaryWordSelectActivity::Mode::Dictionary;
  int marginTop, marginLeft;
  readerTextOrigin(renderer, marginTop, marginLeft);
  const int fontId = SETTINGS.getReaderFontId();
  std::vector<WordSelectNavigator::WordInfo> words;
  std::vector<WordSelectNavigator::Row> rows;
  std::vector<uint8_t> columnWidths;
  std::string textPool;
  std::string nextPageFirstWord;
  std::string prevPageEnd;
  std::unique_ptr<WordSelectionScan> nextPageScan;
  int cellPx = 0;
  int currentPage = 0;
  int pageCount = 0;
  auto wordScan = newWordScan();
  std::vector<CjkWordMerge::TokenGlyphs> scanCells;
  // The page's punctuation, for a flashcard excerpt; none on OOM.
  auto punct = makeUniqueNoThrow<PunctGaps>();
  std::unique_ptr<RubyNotes> ruby;  // its furigana, allocated when the page has some
  {
    // getPage() hands out the section's single page slot: copy everything out under the lock.
    RenderLock lock(*this);
    if (!verticalSection) return;
    currentPage = verticalSection->currentPage;
    pageCount = verticalSection->pageCount;
    const VerticalPage* vpage = verticalSection->getPage();
    if (!vpage) {
      lock.unlock();
      requestUpdate();
      return;
    }
    // Measured while the reader font is loaded: released, its reference glyph reports the line
    // height and every cell comes out too narrow.
    cellPx = verticalCellPx(renderer, fontId);
    if (!buildVerticalWordTokens(renderer, *vpage, fontId, marginLeft, marginTop, cellPx, words, rows, textPool,
                                 wordScan ? &scanCells : nullptr, punct.get(), &ruby, &columnWidths)) {
      return;
    }
    if (wordScan) {
      if (scanCells.size() == words.size()) {
        wordScan->initFromVerticalPage(*vpage, cellPx);
      } else {
        wordScan.reset();
      }
    }
    // A word split by the page turn can still be looked up: the next page's opening characters,
    // one paragraph's worth. Fetched last, since it replaces the page in the slot.
    if (currentPage + 1 < pageCount) {
      if (const VerticalPage* next = verticalSection->getPage(currentPage + 1)) {
        const std::string text = verticalPageTextNoRuby(*next);
        const size_t end = text.find('\n');
        nextPageFirstWord = text.substr(0, std::min<size_t>(end == std::string::npos ? text.size() : end, 32));
        nextPageFirstWord.resize(utf8SafeTruncateBuffer(nextPageFirstWord.c_str(), nextPageFirstWord.size()));
        if (wordScan && !next->glyphs.empty() && !nextPageFirstWord.empty()) {
          wordScan->appendLookupContext(nextPageFirstWord, next->glyphs.front().paragraphIndex);
        }
        // PSRAM boards: the next page's own scan, built now while its glyphs are in the slot and
        // stepped by word-select once this page is merged -- a gloss page turn then opens cached.
        // Built exactly as opening word-select there would: its glyphs, then the page after's start.
        if (wordScan && !highlight && HalMemory::getPsramHeap().totalBytes > 0) {
          nextPageScan = makeUniqueNoThrow<WordSelectionScan>();
          if (nextPageScan) nextPageScan->initFromVerticalPage(*next, cellPx);
        }
      }
    }
    if (nextPageScan && currentPage + 2 < pageCount) {
      if (const VerticalPage* after = verticalSection->getPage(currentPage + 2)) {
        const std::string text = verticalPageTextNoRuby(*after);
        const size_t end = text.find('\n');
        std::string tail = text.substr(0, std::min<size_t>(end == std::string::npos ? text.size() : end, 32));
        tail.resize(utf8SafeTruncateBuffer(tail.c_str(), tail.size()));
        if (!after->glyphs.empty() && !tail.empty()) {
          nextPageScan->appendLookupContext(tail, after->glyphs.front().paragraphIndex);
        }
      }
    }
    // The previous page's last characters: this page's first word may finish a word begun there.
    if (!highlight && currentPage > 0) {
      if (const VerticalPage* prev = verticalSection->getPage(currentPage - 1)) {
        std::string text = verticalPageTextNoRuby(*prev);
        while (!text.empty() && (text.back() == '\n' || text.back() == ' ')) text.pop_back();
        size_t start = text.size();
        for (int n = 0; n < 8 && start > 0; n++) {
          do {
            start--;
          } while (start > 0 && (static_cast<unsigned char>(text[start]) & 0xC0) == 0x80);
        }
        prevPageEnd = text.substr(start);
        const size_t nl = prevPageEnd.rfind('\n');
        if (nl != std::string::npos) prevPageEnd.erase(0, nl + 1);  // the last line only
      }
    }
  }

  std::string chapterTitle;
  const int tocIndex = epub->getTocIndexForSpineIndex(currentSpineIndex);
  if (tocIndex != -1) chapterTitle = epub->getTocItem(tocIndex).title;
  // A highlight keeps the plain chapter title, as on a horizontal page; a lookup's card adds X/Y.
  const std::string quoteChapter = chapterTitle;
  if (pageCount > 0) {
    chapterTitle.resize(FlashcardDeck::chapterTitleKeep(chapterTitle.c_str(), chapterTitle.size()));
    char pos[24];
    snprintf(pos, sizeof(pos), " %d/%d", currentPage + 1, pageCount);
    chapterTitle += pos;
  }
  // Same strip the horizontal path reports: the status bar band the page left below the text.
  const uint8_t statusBarHeight = UITheme::getInstance().getStatusBarHeight();
  const int reservedBottomHeight = SETTINGS.getReaderVerticalMargin() + statusBarHeight;
  const WordSelectNavigator::InitialMarker initialMarker = computeWordSelectMarker();
  pauseMarkerDwell();
  accumulateVisibleSegment();

  auto wordSelect = makeUniqueNoThrow<DictionaryWordSelectActivity>(
      renderer, mappedInput, nullptr, marginLeft, marginTop, epub->getCachePath(), nextPageFirstWord,
      framebufferContainsPage && !highlight, highlight ? 0 : reservedBottomHeight, mode, initialMarker,
      highlight ? std::string() : chapterTitle, pointX, pointY);
  if (!wordSelect) {
    LOG_ERR("EPUB", "OOM: DictionaryWordSelectActivity (vertical)");
    return;
  }
  wordSelect->setNextPageTail(nextPageFirstWord);
  wordSelect->setPrevPageEnd(std::move(prevPageEnd));
  SdDebugLog::log("ERS", "next-page prescan handover (vertical) page=%d given=%d scan=%d", currentPage + 1,
                  nextPageScan ? 1 : 0, wordScan ? 1 : 0);
  if (nextPageScan && wordScan)
    wordSelect->setNextPageScan(std::move(nextPageScan), static_cast<uint16_t>(currentPage + 1));
  wordSelect->setVerticalPage(std::move(words), std::move(rows), std::move(textPool), cellPx,
                              {this, &EpubReaderActivity::paintVerticalPageThunk}, std::move(punct), std::move(ruby),
                              std::move(columnWidths));
  wordSelect->setMarksReloader(this, &EpubReaderActivity::reloadLookupMarksThunk);
  if (!highlight) attachGlossCursorMemory(*wordSelect, currentPage, pageCount);
  wordSelect->setStartAtPageEdge(glossStartEdge_, glossPageSkip_);
  wordSelect->setPhraseStart(phrase);
  // Remove offers the card under the held word, else the saved highlight it is in (as openWordSelect).
  if (select) {
    wordSelect->setSelectDeletable(pageActionHasMark_);
    wordSelect->setCardRemoveTitle(this, &EpubReaderActivity::cardRemoveTitle);
    wordSelect->setCardProbe({this, [](void* self, const int x, const int y, LookupMarks::Mark& out) {
                                return static_cast<EpubReaderActivity*>(self)->verticalLookupMarkAt(x, y, out);
                              }});
    SelectPageHighlight highlights[DictionaryWordSelectActivity::kMaxPageHighlights];
    int highlightCount = 0;
    {
      RenderLock lock(*this);
      if (const VerticalPage* vpage = verticalSection ? verticalSection->getPage() : nullptr) {
        highlightCount = collectVerticalPageHighlights(*vpage, marginLeft, marginTop, highlights,
                                                       DictionaryWordSelectActivity::kMaxPageHighlights);
      }
    }
    wordSelect->setPageHighlights(highlights, highlightCount, BOOKMARKS.clock());
  }
  // As on a horizontal page (openWordSelect): touch boards draw no hints over the bar's strip.
  if (!highlight && mappedInput.hasTouch()) {
    wordSelect->setStatusBarPainter(
        {this, [](void* self) { static_cast<const EpubReaderActivity*>(self)->renderStatusBar(); }});
  }
  if (phrase && pageActionHasMark_ && pageActionMark_.multiWord) wordSelect->setPhraseMark(pageActionMark_);
  if (wordScan) {
    wordSelect->setBookPath(epub->getPath());
    wordSelect->setWordScan(std::move(wordScan), wordScanCachePath(), static_cast<uint16_t>(currentSpineIndex),
                            static_cast<uint16_t>(currentPage), std::move(scanCells));
  }
  const uint16_t spine = static_cast<uint16_t>(currentSpineIndex);
  wordSelectStarted_ = true;
  startActivityForResult(std::move(wordSelect), [this, spine, currentPage, pageCount, quoteChapter, cellPx, marginLeft,
                                                 marginTop](const ActivityResult& result) {
    ignoreBackUntilRelease = true;
    if (const auto* turn = std::get_if<GlossPageTurnResult>(&result.data)) {
      acceptGlossPageTurn(*turn);
      return;
    }
    glossHops_ = 0;  // the box closed on a page it stopped on
    if (const auto* act = std::get_if<SelectionActionResult>(&result.data)) {
      if (act->action == SelectionActionResult::Action::LookUpGloss) {
        // Select mode drew its handles and bar over the page: word select repaints it.
        openVerticalWordSelect(/*framebufferContainsPage=*/false, act->x, act->y);
        return;
      }
      // DeleteMark: Remove on the card under the held word (highlights come back as HighlightRangeResult).
      if (act->action == SelectionActionResult::Action::DeleteMark) adoptSelectedCard(*act);
      if (act->action == SelectionActionResult::Action::DeleteMark && pageActionHasMark_) {
        promptDeleteMarkedCard(!act->skipConfirm);
      } else {
        requestUpdate();
      }
      return;
    }
    const auto* hr = result.isCancelled ? nullptr : std::get_if<HighlightRangeResult>(&result.data);
    if (!hr) {
      // A lookup enrolls a flashcard, which anchors the underline drawn on the repaint below.
      reloadLookupMarks();
      requestUpdate();
      return;
    }
    if (applySelectHighlightEdits(*hr)) {
      requestUpdate();
      return;
    }
    // The exact chapter offset of the quote's first character: it places the quote in either
    // layout (a horizontal page lands on it, this one marks from it even for one character).
    uint32_t startOffset = 0;
    {
      RenderLock lock(*this);
      if (const VerticalPage* vpage = verticalSection ? verticalSection->getPage() : nullptr) {
        VerticalPageMarks::offsetOfToken(renderer, *vpage, SETTINGS.getReaderFontId(), marginLeft, marginTop, cellPx,
                                         static_cast<uint16_t>(std::max(0, hr->startWordIndex)), startOffset);
      }
    }
    const float progress = pageCount > 0 ? static_cast<float>(currentPage) / static_cast<float>(pageCount) : 0.0f;
    SdDebugLog::log("PGM", "save vertical spine=%u page=%d/%d off=%u sw=%d ew=%d \"%.63s\"", spine, currentPage + 1,
                    pageCount, static_cast<unsigned>(startOffset), hr->startWordIndex, hr->endWordIndex,
                    hr->previewText.c_str());
    QuoteToAdd q;
    q.spine = spine;
    q.progress = progress;
    q.startWord = static_cast<uint16_t>(std::max(0, hr->startWordIndex));
    q.endWord = static_cast<uint16_t>(std::max(0, hr->endWordIndex));
    q.pageCount = pageCount;
    q.chapterTitle = quoteChapter;
    q.preview = hr->previewText;
    q.page = currentPage;
    q.visibleOffset = startOffset;
    addQuoteNow(q);
    requestUpdate();
  });
}
