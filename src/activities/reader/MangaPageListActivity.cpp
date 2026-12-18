#include "MangaPageListActivity.h"

#include <Bitmap.h>
#include <BmpToBmpConverter.h>
#include <FsHelpers.h>
#include <GfxRenderer.h>
#include <HalDisplay.h>
#include <HalStorage.h>
#include <JpegToBmpConverter.h>
#include <Logging.h>
#include <Memory.h>
#include <PngToBmpConverter.h>

#include <algorithm>
#include <cstring>
#include <utility>

#include "MappedInputManager.h"
#include "SdDebugLog.h"
#include "activities/RenderLock.h"
#include "components/ListCursor.h"
#include "components/UIScale.h"
#include "components/UITheme.h"
#include "fontIds.h"

namespace fui = freeink::ui;

namespace {
// Holds a thumbnail's square in a row whose picture is not made yet.
constexpr uint8_t kBlankBit[1] = {0};
// The inverted copy of a row's picture (night mode, or a selected row drawn in white on black);
// one row is drawn at a time, so one buffer serves them all.
constexpr int kThumbBoxMax = 128;
constexpr unsigned long ENTER_DELETE_MODE_MS = 700;  // as EPUB's bookmark list
uint8_t invertedScratch[(kThumbBoxMax + 7) / 8 * kThumbBoxMax];
}  // namespace

MangaPageListActivity::MangaPageListActivity(GfxRenderer& renderer, MappedInputManager& mappedInput, const StrId title,
                                             const StrId emptyText, std::vector<Entry> entries, const int selected)
    : UiListActivity("MangaPageList", renderer, mappedInput),
      title(title),
      emptyText(emptyText),
      entries(std::move(entries)),
      initialSelected(selected) {}

MangaPageListActivity::MangaPageListActivity(GfxRenderer& renderer, MappedInputManager& mappedInput, const StrId title,
                                             const uint32_t pageCount, const uint32_t selected, std::string thumbDir,
                                             const ThumbSource source)
    : UiListActivity("MangaPageList", renderer, mappedInput),
      title(title),
      initialSelected(static_cast<int>(selected)),
      pagesMode(true),
      pageCount(pageCount),
      thumbDir(std::move(thumbDir)),
      source(source) {}

void MangaPageListActivity::onEnter() {
  UiListActivity::onEnter();
  if (pagesMode) {
    // About a tenth of the screen's height: six or so rows a screen.
    if (!thumbDir.empty()) thumbBox = std::clamp(renderer.getScreenHeight() / 10, 48, kThumbBoxMax);
    if (pageCount > 0) nav.selected = std::clamp(initialSelected, 0, static_cast<int>(pageCount) - 1);
    return;
  }
  rebuildRows();
  if (!entries.empty()) nav.selected = std::clamp(initialSelected, 0, static_cast<int>(entries.size()) - 1);
}

void MangaPageListActivity::rebuildRows() {
  rowItems.clear();
  rowItems.reserve(entries.size());
  for (const auto& entry : entries) {
    fui::ListItem item;
    item.label = entry.label.c_str();
    item.actionValue = static_cast<int16_t>(rowItems.size());
    rowItems.push_back(item);
  }
}

void MangaPageListActivity::onRowLongPress(const int index) {
  if (!deletable() || confirmPopup.isActive() || index < 0 || index >= listCount()) return;
  app.clearTapFlash();
  nav.selected = index;
  ListCursor::reveal();
  showDeleteConfirmation();
}

bool MangaPageListActivity::canSwipeDelete(const int /*index*/) const {
  return deletable() && !confirmPopup.isActive();
}

void MangaPageListActivity::swipeDelete(const int /*index*/) { showDeleteConfirmation(); }

void MangaPageListActivity::swipeDeleteHeld(const int /*index*/) {
  if (!confirmPopup.isActive()) deleteSelected();
}

bool MangaPageListActivity::handleCustomInput() {
  if (!deletable() && !confirmPopup.isActive() && !popupClosing) return false;
  if (confirmPopup.handleInput(mappedInput, [this] { requestUpdate(); })) {
    // The press closed the popup: swallow its release (Back would leave, Confirm would open).
    popupClosing = !confirmPopup.isActive();
    return true;
  }
  if (popupClosing) {
    if (mappedInput.isPressed(MappedInputManager::Button::Back) ||
        mappedInput.isPressed(MappedInputManager::Button::Confirm)) {
      return true;
    }
    popupClosing = false;
    if (mappedInput.wasReleased(MappedInputManager::Button::Back) ||
        mappedInput.wasReleased(MappedInputManager::Button::Confirm)) {
      return true;
    }
  }
  return false;
}

void MangaPageListActivity::showDeleteConfirmation() {
  if (!deletable() || confirmPopup.isActive()) return;
  const char* options[] = {tr(STR_CANCEL), tr(STR_DELETE)};
  listUnderPopupStale.store(true);
  confirmPopup.show(tr(STR_CONFIRM_DELETE_BOOKMARK), options, 2, 0, [this](const int idx) {
    if (idx == 1) deleteSelected();
    requestUpdate();
  });
  requestUpdate();
}

void MangaPageListActivity::deleteSelected() {
  if (!deletable() || nav.selected < 0 || nav.selected >= listCount()) return;
  {
    // rowItems points into entries' labels, read by the render task.
    RenderLock lock(*this);
    const auto index = static_cast<size_t>(nav.selected);
    remover.remove(remover.ctx, entries[index].key);
    entries.erase(entries.begin() + static_cast<std::ptrdiff_t>(index));
    rebuildRows();
    if (nav.selected >= listCount() && nav.selected > 0) nav.selected--;
    nav.follow(listCount());
  }
  requestUpdate(true);
}

void MangaPageListActivity::render(RenderLock&& lock) {
  // The popup draws over the list it was opened on; a list changed under it is redrawn first.
  if (confirmPopup.isActive() && listUnderPopupStale.exchange(false)) {
    renderListFrame(
        [](void* ctx) {
          auto* self = static_cast<MangaPageListActivity*>(ctx);
          self->renderer.clearScreen();
          self->drawChrome();
          self->renderUi();
        },
        this);
  }
  if (confirmPopup.processRender(renderer, mappedInput)) return;
  UiListActivity::render(std::move(lock));
}

void MangaPageListActivity::activateIndex(const int index) {
  app.clearTapFlash();
  if (index < 0 || index >= listCount()) return;
  nav.selected = index;
  closing = true;
  setResult(pagesMode ? PageResult{static_cast<uint32_t>(index)}
                      : PageResult{entries[index].page, entries[index].panel});
  finish();
}

void MangaPageListActivity::loop() {
  UiListActivity::loop();
  if (closing || !pagesMode || thumbBox <= 0) return;
  // Saved pictures load together; a new one is made one a tick, so a press waits for one at most.
  if (fillThumbs()) requestUpdate();
}

void MangaPageListActivity::pageRow(void* ctx, const uint16_t index, fui::ListItem& item) {
  auto* self = static_cast<MangaPageListActivity*>(ctx);
  snprintf(self->rowLabel, sizeof(self->rowLabel), tr(STR_PAGE_NUMBER_FORMAT), static_cast<unsigned>(index) + 1);
  item.label = self->rowLabel;
  item.actionValue = static_cast<int16_t>(index);
  if (self->thumbBox <= 0) return;
  item.icon = fui::BitmapRef{kBlankBit, 1, 1, fui::BitmapFormat::BW1, false};
  const Thumb* thumb = self->thumbFor(index);
  if (!thumb || !thumb->bits) return;
  item.icon = fui::BitmapRef{thumb->bits.get(), thumb->width, thumb->height, fui::BitmapFormat::BW1, false};
  // Night mode inverts the whole frame on the way out: a picture is drawn inverted to land upright,
  // as book images are (GfxRenderer::preserveImagePolarity). A white-on-black selected row flips it again.
  const bool selectedFlip = self->invertSelected && static_cast<int>(index) == self->drawnSelected;
  if (selectedFlip != display.isInverted()) {
    const size_t bytes = static_cast<size_t>((thumb->width + 7) / 8) * thumb->height;
    for (size_t i = 0; i < bytes; i++) invertedScratch[i] = static_cast<uint8_t>(~thumb->bits[i]);
    item.icon.data = invertedScratch;
  }
}

const MangaPageListActivity::Thumb* MangaPageListActivity::thumbFor(const uint32_t page) const {
  for (const auto& thumb : thumbs) {
    if (thumb.page == page) return &thumb;
  }
  return nullptr;
}

bool MangaPageListActivity::fillThumbs() {
  int first = 0;
  int last = -1;
  {
    RenderLock lock(*this);                // the render task writes the viewport mid-build
    if (nav.drawnRows <= 0) return false;  // not drawn yet: top is not on the current page
    first = std::max(0, nav.top);
    last = std::min(static_cast<int>(pageCount) - 1, nav.top + std::max(1, nav.pageRows()) - 1);
  }
  bool changed = false;
  for (int page = first; page <= last; page++) {
    if (thumbFor(static_cast<uint32_t>(page))) continue;
    // A slot outside the rows on screen.
    Thumb* slot = nullptr;
    for (auto& thumb : thumbs) {
      if (thumb.page == UINT32_MAX || static_cast<int>(thumb.page) < first || static_cast<int>(thumb.page) > last) {
        slot = &thumb;
        break;
      }
    }
    if (!slot) break;

    char name[40];
    snprintf(name, sizeof(name), "/pthumb_%u_%d.bmp", static_cast<unsigned>(page), thumbBox);
    const std::string path = thumbDir + name;
    Thumb made;
    made.page = static_cast<uint32_t>(page);
    bool generated = false;
    {
      RenderLock lock(*this);
      bool have = Storage.exists(path.c_str());
      if (!have) {
        const unsigned long start = millis();
        // The loan returns the frame white: every list frame is drawn whole (UiListActivity::render).
        GfxRenderer::FrameBufferLoan loan(renderer);
        have = makeThumbFile(static_cast<uint32_t>(page), path);
        generated = true;
        SdDebugLog::log("MANGA", "page thumb %d %s %lums free=%u", page, have ? "made" : "FAILED", millis() - start,
                        static_cast<unsigned>(ESP.getFreeHeap()));
      }
      made.failed = !(have && loadThumb(path, made));
      *slot = std::move(made);  // the row provider reads the slots on the render task
    }
    changed = true;
    // Saved pictures fill the screen in one refresh; a made one shows before the next is made.
    if (generated) break;
  }
  return changed;
}

bool MangaPageListActivity::makeThumbFile(const uint32_t page, const std::string& out) const {
  if (!source.imagePath) return false;
  const std::string image = source.imagePath(source.ctx, page);
  if (image.empty()) return false;
  bool ok = false;
  {
    HalFile src;
    HalFile dst;
    if (!Storage.openFileForRead("MPL", image, src) || !Storage.openFileForWrite("MPL", out, dst)) return false;
    // Contain-fit: one side exactly the box, so the row draws it unscaled.
    if (FsHelpers::hasJpgExtension(image)) {
      ok = JpegToBmpConverter::jpegFileTo1BitBmpStreamWithSize(src, dst, thumbBox, thumbBox, /*crop=*/false);
    } else if (FsHelpers::hasPngExtension(image)) {
      ok = PngToBmpConverter::pngFileTo1BitBmpStreamWithSize(src, dst, thumbBox, thumbBox, /*crop=*/false);
    } else if (FsHelpers::hasBmpExtension(image)) {
      ok = BmpToBmpConverter::bmpFileTo1BitBmpStreamWithSize(src, dst, thumbBox, thumbBox);
    }
    dst.close();  // before remove() on the same path
  }
  if (!ok) Storage.remove(out.c_str());
  return ok;
}

bool MangaPageListActivity::loadThumb(const std::string& path, Thumb& slot) const {
  HalFile file;
  if (!Storage.openFileForRead("MPL", path, file)) return false;
  Bitmap bitmap(file);
  if (bitmap.parseHeaders() != BmpReaderError::Ok) return false;
  const int w = bitmap.getWidth();
  const int h = bitmap.getHeight();
  if (w <= 0 || h <= 0 || w > kThumbBoxMax || h > kThumbBoxMax) return false;
  const int stride = (w + 7) / 8;
  auto bits = makeUniqueNoThrow<uint8_t[]>(static_cast<size_t>(stride) * h);
  auto row = makeUniqueNoThrow<uint8_t[]>(static_cast<size_t>((w + 3) / 4));
  auto raw = makeUniqueNoThrow<uint8_t[]>(static_cast<size_t>(bitmap.getRowBytes()));
  if (!bits || !row || !raw) {
    LOG_ERR("MPL", "OOM: page thumb %dx%d", w, h);
    return false;
  }
  memset(bits.get(), 0, static_cast<size_t>(stride) * h);
  for (int y = 0; y < h; y++) {
    if (bitmap.readNextRow(row.get(), raw.get()) != BmpReaderError::Ok) return false;
    const int outY = bitmap.isTopDown() ? y : h - 1 - y;
    uint8_t* out = bits.get() + static_cast<size_t>(outY) * stride;
    for (int x = 0; x < w; x++) {
      // Two bits a pixel, 0 = black .. 3 = white.
      const uint8_t level = (row[x >> 2] >> (6 - 2 * (x & 3))) & 0x03;
      if (level < 2) out[x >> 3] |= static_cast<uint8_t>(0x80 >> (x & 7));
    }
  }
  slot.width = static_cast<uint16_t>(w);
  slot.height = static_cast<uint16_t>(h);
  slot.bits = std::move(bits);
  return true;
}

bool MangaPageListActivity::handleButtons() {
  if (mappedInput.wasReleased(MappedInputManager::Button::Back)) {
    closing = true;
    ActivityResult result;
    result.isCancelled = true;
    setResult(std::move(result));
    finish();
    return true;
  }
  if (mappedInput.wasReleased(MappedInputManager::Button::Confirm)) {
    activateIndex(nav.selected);
    return true;
  }
  // Hold Confirm on a bookmark: prompt to delete it.
  if (deletable() && mappedInput.isPressed(MappedInputManager::Button::Confirm) &&
      mappedInput.getHeldTime() > ENTER_DELETE_MODE_MS) {
    showDeleteConfirmation();
  }
  return false;
}

void MangaPageListActivity::buildScreen(UiScreen& screen) {
  const auto& metrics = UITheme::getInstance().getMetrics();
  const Rect safe = UITheme::getInstance().getScreenSafeArea(renderer, true, false);
  screen.setContentMargin(fui::Insets{static_cast<int16_t>(safe.y + metrics.topPadding + metrics.headerHeight),
                                      static_cast<int16_t>(renderer.getScreenWidth() - (safe.x + safe.width)),
                                      static_cast<int16_t>(renderer.getScreenHeight() - (safe.y + safe.height)),
                                      static_cast<int16_t>(safe.x)});
  screen.spacer(static_cast<int16_t>(metrics.verticalSpacing));
  if (pagesMode) {
    fui::ListProps props;
    props.count = static_cast<uint16_t>(std::min<uint32_t>(pageCount, UINT16_MAX));
    props.rowProvider = &MangaPageListActivity::pageRow;
    props.rowProviderCtx = this;
    props.action = ACTION_ROW;
    props.inputMask = fui::InputTouch;
    props.labelText = screen.theme().smallText;
    if (thumbBox > 0) props.iconSize = static_cast<int16_t>(thumbBox);
    // Rows as tall as a picture plus a gap, so paging and the visible count match what is drawn.
    syncListViewport(screen, props, false, thumbBox > 0 ? static_cast<int16_t>(thumbBox + 8) : 0);
    // An inverted-fill selection paints the row's picture in white: give it the negative.
    const auto& theme = screen.theme();
    const fui::StyleSet styles = theme.listRow.unset() ? fui::defaultListRowStyles() : theme.listRow;
    invertSelected = theme.listSelectionStyle == fui::SelectionStyle::InvertFill &&
                     styles.selected.foreground.color == fui::Color::White;
    drawnSelected = props.selectedIndex;
    screen.list(props);
    return;
  }
  if (rowItems.empty()) {
    screen.centeredText(I18N.get(emptyText), screen.theme().smallText);
    return;
  }
  fui::ListProps props;
  props.items = rowItems.data();
  props.count = static_cast<uint16_t>(rowItems.size());
  props.action = ACTION_ROW;
  props.inputMask = fui::InputTouch;
  props.labelText = screen.theme().smallText;
  props.labelText.maxLines = 2;
  if (deletable()) {
    props.inputMask = fui::InputTouch | fui::InputLongPress;
    if (!mappedInput.hasTouch()) {
      const auto& metrics = UITheme::getInstance().getMetrics();
      const int helpLineHeight = renderer.getLineHeight(uiScaleSpec().smallFontId);
      const fui::Rect band = screen.takeBottom(static_cast<int16_t>(helpLineHeight + metrics.verticalSpacing));
      GUI.drawHelpText(renderer, Rect{band.x, band.y + metrics.verticalSpacing, band.width, helpLineHeight},
                       tr(STR_HOLD_CONFIRM_TO_DELETE));
    }
  }
  syncListViewport(screen, props);
  if (deletable()) configureSwipeDelete(screen, props);
  screen.list(props);
}

void MangaPageListActivity::drawChrome() {
  const auto& metrics = UITheme::getInstance().getMetrics();
  const Rect safe = UITheme::getInstance().getScreenSafeArea(renderer, true, false);
  const int titleFontId = uiScaleSpec().titleFontId;
  const char* text = I18N.get(title);
  const int titleWidth = renderer.getTextWidth(titleFontId, text, EpdFontFamily::BOLD);
  const int titleX = safe.x + (safe.width - titleWidth) / 2;
  const int titleY = safe.y + metrics.topPadding + (metrics.headerHeight - renderer.getLineHeight(titleFontId)) / 2;
  renderer.drawText(titleFontId, titleX, titleY, text, true, EpdFontFamily::BOLD);
}
