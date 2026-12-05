#pragma once

#include <GfxRenderer.h>
#include <HalStorage.h>
#include <I18n.h>

#include <functional>
#include <string>

#include "activities/RenderLock.h"
#include "components/UITheme.h"

// "Loading..." over the launching screen while a cached book opens, so the 2-5 s of font and
// page setup does not look like a hang. Drawn BEFORE the activity switch: the switch arms the
// scrub for the reader's first page (ActivityManager.cpp), and a popup drawn after it would
// consume that scrub and leave the first page on a plain FAST refresh.
//
// Skipped for a first open (no book.bin): ReaderActivity shows "Indexing..." instead. Skipped
// when a promotion is already pending, for the same reason as above.
//
// Takes the render lock, so the caller must not hold it.
// The book has been opened before (its cache exists), so it opens without "Indexing...".
inline bool bookIsCached(const std::string& path) {
  // Same key as Epub's cache dir (Epub.cpp: "/epub_" + hash of the path).
  const std::string bookBin = "/.crosspoint/epub_" + std::to_string(std::hash<std::string>{}(path)) + "/book.bin";
  return Storage.exists(bookBin.c_str());
}

inline void showBookOpeningPopup(const GfxRenderer& renderer, const std::string& path) {
  if (renderer.hasPendingPromotion() || !bookIsCached(path)) return;
  RenderLock lock;
  GUI.drawPopup(renderer, tr(STR_LOADING_POPUP));
}
