#include "ClearCacheActivity.h"

#include <Epub.h>
#include <GfxRenderer.h>
#include <HalStorage.h>
#include <I18n.h>
#include <Logging.h>

#include "MappedInputManager.h"
#include "components/UITheme.h"
#include "fontIds.h"
#include "util/BookCacheUtils.h"

void ClearCacheActivity::onEnter() {
  actionBar_.layout(renderer, mappedInput.hasTouch(), UI_10_FONT_ID, 2);
  Activity::onEnter();

  // Prune scans first and previews the result; clear-all warns before wiping.
  state = mode_ == Mode::PruneOrphans ? SCANNING : WARNING;
  requestUpdate();
}

void ClearCacheActivity::onExit() { Activity::onExit(); }

void ClearCacheActivity::render(RenderLock&&) {
  const auto& metrics = UITheme::getInstance().getMetrics();
  const auto pageHeight = renderer.getScreenHeight();
  const Rect safe = UITheme::getInstance().getScreenSafeArea(renderer, true, false);

  renderer.clearScreen();

  const bool prune = mode_ == Mode::PruneOrphans;
  const bool repaginate = mode_ == Mode::RepaginateAll;
  const bool covers = mode_ == Mode::RebuildCovers;

  GUI.drawHeader(renderer, UITheme::getInstance().getSafeHeaderRect(renderer),
                 prune        ? tr(STR_REMOVE_ORPHANED_CACHES)
                 : repaginate ? tr(STR_REPAGINATE_BOOKS)
                 : covers     ? tr(STR_REBUILD_COVERS)
                              : tr(STR_CLEAR_READING_CACHE));

  if (state == WARNING) {
    // Clear-all, repaginate and rebuild-covers; prune previews via SCANNING/PREVIEW instead.
    if (covers) {
      UITheme::drawCenteredText(renderer, safe, UI_10_FONT_ID, pageHeight / 2 - 30, tr(STR_REBUILD_COVERS_WARNING_1),
                                true);
      UITheme::drawCenteredText(renderer, safe, UI_10_FONT_ID, pageHeight / 2 + 10, tr(STR_REBUILD_COVERS_WARNING_2),
                                true);
    } else if (repaginate) {
      UITheme::drawCenteredText(renderer, safe, UI_10_FONT_ID, pageHeight / 2 - 45, tr(STR_REPAGINATE_WARNING_1), true);
      UITheme::drawCenteredText(renderer, safe, UI_10_FONT_ID, pageHeight / 2 - 15, tr(STR_REPAGINATE_WARNING_2), true,
                                EpdFontFamily::BOLD);
      UITheme::drawCenteredText(renderer, safe, UI_10_FONT_ID, pageHeight / 2 + 25, tr(STR_REPAGINATE_WARNING_3), true);
    } else {
      UITheme::drawCenteredText(renderer, safe, UI_10_FONT_ID, pageHeight / 2 - 60, tr(STR_CLEAR_CACHE_WARNING_1),
                                true);
      UITheme::drawCenteredText(renderer, safe, UI_10_FONT_ID, pageHeight / 2 - 30, tr(STR_CLEAR_CACHE_WARNING_2), true,
                                EpdFontFamily::BOLD);
      UITheme::drawCenteredText(renderer, safe, UI_10_FONT_ID, pageHeight / 2 + 10, tr(STR_CLEAR_CACHE_WARNING_3),
                                true);
      UITheme::drawCenteredText(renderer, safe, UI_10_FONT_ID, pageHeight / 2 + 30, tr(STR_CLEAR_CACHE_WARNING_4),
                                true);
    }

    if (actionBar_.active()) {
      const char* barLabels[] = {tr(STR_CANCEL), tr(STR_CLEAR_BUTTON)};
      actionBar_.draw(renderer, UI_10_FONT_ID, barLabels);
    }
    const auto labels = mappedInput.mapLabels(tr(STR_CANCEL), tr(STR_CLEAR_BUTTON), "", "");
    GUI.drawButtonHints(renderer, labels.btn1, labels.btn2, labels.btn3, labels.btn4);
    renderer.displayBuffer();
    return;
  }

  if (state == SCANNING) {
    UITheme::drawCenteredText(renderer, safe, UI_10_FONT_ID, pageHeight / 2, tr(STR_SCANNING_CACHES));
    renderer.displayBuffer();
    return;
  }

  if (state == PREVIEW) {
    if (orphanDirs_.empty()) {
      UITheme::drawCenteredText(renderer, safe, UI_10_FONT_ID, pageHeight / 2, tr(STR_NO_ORPHANED_CACHES), true,
                                EpdFontFamily::BOLD);
      const auto labels = mappedInput.mapLabels(tr(STR_BACK), "", "", "");
      GUI.drawButtonHints(renderer, labels.btn1, labels.btn2, labels.btn3, labels.btn4);
      renderer.displayBuffer();
      return;
    }
    std::string foundText =
        std::to_string(static_cast<int>(orphanDirs_.size())) + " " + std::string(tr(STR_ORPHANED_CACHES_FOUND));
    UITheme::drawCenteredText(renderer, safe, UI_10_FONT_ID, pageHeight / 2 - 15, foundText.c_str(), true,
                              EpdFontFamily::BOLD);
    UITheme::drawCenteredText(renderer, safe, UI_10_FONT_ID, pageHeight / 2 + 20, tr(STR_PRUNE_CACHE_WARNING_3), true);

    if (actionBar_.active()) {
      const char* barLabels[] = {tr(STR_CANCEL), tr(STR_REMOVE_BUTTON)};
      actionBar_.draw(renderer, UI_10_FONT_ID, barLabels);
    }
    const auto labels = mappedInput.mapLabels(tr(STR_CANCEL), tr(STR_REMOVE_BUTTON), "", "");
    GUI.drawButtonHints(renderer, labels.btn1, labels.btn2, labels.btn3, labels.btn4);
    renderer.displayBuffer();
    return;
  }

  if (state == CLEARING) {
    UITheme::drawCenteredText(renderer, safe, UI_10_FONT_ID, pageHeight / 2, tr(STR_CLEARING_CACHE));
    renderer.displayBuffer();
    return;
  }

  if (state == SUCCESS) {
    UITheme::drawCenteredText(renderer, safe, UI_10_FONT_ID, pageHeight / 2 - 20,
                              prune        ? tr(STR_ORPHANS_REMOVED)
                              : repaginate ? tr(STR_PAGINATION_CLEARED)
                              : covers     ? tr(STR_COVERS_CLEARED)
                                           : tr(STR_CACHE_CLEARED),
                              true, EpdFontFamily::BOLD);
    std::string resultText = std::to_string(clearedCount) + " " + std::string(tr(STR_ITEMS_REMOVED));
    if (failedCount > 0) {
      resultText += ", " + std::to_string(failedCount) + " " + std::string(tr(STR_FAILED_LOWER));
    }
    UITheme::drawCenteredText(renderer, safe, UI_10_FONT_ID, pageHeight / 2 + 10, resultText.c_str());

    const auto labels = mappedInput.mapLabels(tr(STR_BACK), "", "", "");
    GUI.drawButtonHints(renderer, labels.btn1, labels.btn2, labels.btn3, labels.btn4);
    renderer.displayBuffer();
    return;
  }

  if (state == FAILED) {
    UITheme::drawCenteredText(renderer, safe, UI_10_FONT_ID, pageHeight / 2 - 20, tr(STR_CLEAR_CACHE_FAILED), true,
                              EpdFontFamily::BOLD);
    UITheme::drawCenteredText(renderer, safe, UI_10_FONT_ID, pageHeight / 2 + 10, tr(STR_CHECK_SERIAL_OUTPUT));

    const auto labels = mappedInput.mapLabels(tr(STR_BACK), "", "", "");
    GUI.drawButtonHints(renderer, labels.btn1, labels.btn2, labels.btn3, labels.btn4);
    renderer.displayBuffer();
    return;
  }
}

// Delete every thumb_*.bmp in one book cache dir. Returns how many went, or -1 if the
// directory could not be opened. Collect-then-delete: removing an entry while the same
// directory handle is mid-iteration is what openNextFile() cannot be asked to survive.
static int removeThumbsIn(const String& bookCacheDir) {
  auto dir = Storage.open(bookCacheDir.c_str());
  if (!dir || !dir.isDirectory()) {
    if (dir) dir.close();
    return -1;
  }

  std::vector<std::string> thumbs;
  char name[128];
  for (auto file = dir.openNextFile(); file; file = dir.openNextFile()) {
    file.getName(name, sizeof(name));
    const bool isDir = file.isDirectory();
    file.close();
    if (isDir) continue;
    const std::string entry(name);
    // thumb_<h>.bmp (cover-fit) and thumb_<w>x<h>.bmp (contain-fit) alike.
    if (entry.rfind("thumb_", 0) == 0 && entry.size() > 4 && entry.compare(entry.size() - 4, 4, ".bmp") == 0) {
      thumbs.push_back(entry);
    }
  }
  dir.close();

  int removed = 0;
  for (const auto& thumb : thumbs) {
    const String path = bookCacheDir + "/" + String(thumb.c_str());
    if (Storage.remove(path.c_str())) {
      removed++;
    } else {
      LOG_ERR("CLEAR_CACHE", "Failed to remove thumb: %s", path.c_str());
    }
  }
  return removed;
}

void ClearCacheActivity::clearCache() {
  LOG_DBG("CLEAR_CACHE", "Clearing cache...");

  // Open .crosspoint directory
  auto root = Storage.open("/.crosspoint");
  if (!root || !root.isDirectory()) {
    LOG_DBG("CLEAR_CACHE", "Failed to open cache directory");
    if (root) root.close();
    state = FAILED;
    requestUpdate();
    return;
  }

  clearedCount = 0;
  failedCount = 0;
  char name[128];

  // Iterate through all entries in the directory
  for (auto file = root.openNextFile(); file; file = root.openNextFile()) {
    file.getName(name, sizeof(name));
    String itemName(name);

    // Only delete directories matching known book cache names.
    if (file.isDirectory() && isBookCacheDirectoryName(itemName.c_str())) {
      String fullPath = "/.crosspoint/" + itemName;
      // RepaginateAll drops the cached stylesheet and page layout, leaving book.bin, progress.bin
      // and the cover in place. A book that has never been opened has neither file; that is not a
      // failure, so it is skipped rather than counted.
      if (mode_ == Mode::RebuildCovers) {
        file.close();
        const int removed = removeThumbsIn(fullPath);
        if (removed < 0) {
          failedCount++;
        } else if (removed > 0) {
          // A book with no thumbnails yet is not a failure, just nothing to do.
          clearedCount += removed;
        }
        continue;
      }
      if (mode_ == Mode::RepaginateAll) {
        file.close();
        // css_rules.cache is written once and reused forever — Epub::load() re-parses the
        // stylesheets only when it is absent, so dropping the pagination alone would re-flow
        // each chapter against the very rules that produced the layout being discarded.
        const String cssCache = fullPath + "/css_rules.cache";
        const bool cssDropped = Storage.exists(cssCache.c_str()) && Storage.remove(cssCache.c_str());
        // Vertical-text layouts are pagination too.
        const String vsections = fullPath + "/vsections";
        if (Storage.exists(vsections.c_str())) Storage.removeDir(vsections.c_str());
        fullPath += "/sections";
        if (!Storage.exists(fullPath.c_str())) {
          if (cssDropped) {
            clearedCount++;
          }
          continue;
        }
      } else {
        file.close();  // Close before attempting to delete
      }
      LOG_DBG("CLEAR_CACHE", "Removing cache: %s", fullPath.c_str());

      if (Storage.removeDir(fullPath.c_str())) {
        clearedCount++;
      } else {
        LOG_ERR("CLEAR_CACHE", "Failed to remove: %s", fullPath.c_str());
        failedCount++;
      }
    } else {
      file.close();
    }
  }
  root.close();

  LOG_DBG("CLEAR_CACHE", "Cache cleared: %d removed, %d failed", clearedCount, failedCount);

  if (mode_ == Mode::RebuildCovers) {
    // A cover that failed to decode earlier this session is blocklisted by thumb path; the
    // paths just went, so drop the blocklist too or the rebuild skips those very books.
    Epub::forgetFailedThumbs();
  }

  state = SUCCESS;
  requestUpdate();
}

void ClearCacheActivity::scanOrphans() {
  LOG_DBG("CLEAR_CACHE", "Scanning for orphaned caches...");

  orphanDirs_.clear();
  orphanDirs_.reserve(16);
  scanResult_ = scanOrphanCaches(orphanDirs_);

  LOG_DBG("CLEAR_CACHE", "Scan done: %d orphans, %d kept, %d skipped", scanResult_.removed, scanResult_.kept,
          scanResult_.skipped);

  state = PREVIEW;
  requestUpdate();
}

void ClearCacheActivity::removeScannedOrphans() {
  LOG_DBG("CLEAR_CACHE", "Removing %d orphaned caches...", static_cast<int>(orphanDirs_.size()));

  const CachePruneResult res = removeOrphanCaches(orphanDirs_);
  clearedCount = res.removed;
  failedCount = res.failed;

  LOG_DBG("CLEAR_CACHE", "Prune done: %d removed, %d failed", res.removed, res.failed);

  state = SUCCESS;
  requestUpdate();
}

void ClearCacheActivity::loop() {
  if (state == SCANNING) {
    // SCANNING screen is already painted by the time loop() runs; scan now, then preview.
    scanOrphans();
    return;
  }

  // A tap on the on-screen boxes answers the two states that ask a question.
  // Only the states that draw the bar: a finger elsewhere must not paint it over another screen.
  const int tappedButton = state == WARNING || state == PREVIEW ? actionBar_.poll(renderer, mappedInput) : -1;

  if (state == WARNING) {
    if (tappedButton == 0) {
      goBack();
      return;
    }
    if (mappedInput.wasPressed(MappedInputManager::Button::Confirm) || tappedButton == 1) {
      LOG_DBG("CLEAR_CACHE", "User confirmed, starting cache clear");
      {
        RenderLock lock(*this);
        state = CLEARING;
      }
      requestUpdateAndWait();

      clearCache();
    }

    if (mappedInput.wasPressed(MappedInputManager::Button::Back)) {
      LOG_DBG("CLEAR_CACHE", "User cancelled");
      goBack();
    }
    return;
  }

  if (state == PREVIEW) {
    if (tappedButton == 0) {
      goBack();
      return;
    }
    if (!orphanDirs_.empty() && (mappedInput.wasPressed(MappedInputManager::Button::Confirm) || tappedButton == 1)) {
      LOG_DBG("CLEAR_CACHE", "User confirmed, removing orphans");
      {
        RenderLock lock(*this);
        state = CLEARING;
      }
      requestUpdateAndWait();

      removeScannedOrphans();
      return;
    }

    if (mappedInput.wasPressed(MappedInputManager::Button::Back)) {
      LOG_DBG("CLEAR_CACHE", "User cancelled");
      goBack();
    }
    return;
  }

  if (state == SUCCESS || state == FAILED) {
    if (mappedInput.wasPressed(MappedInputManager::Button::Back)) {
      goBack();
    }
    return;
  }
}
