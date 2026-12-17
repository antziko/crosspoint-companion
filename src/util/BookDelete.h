#pragma once

#include <FsHelpers.h>
#include <HalStorage.h>
#include <Logging.h>
#include <MangaPanel.h>

#include <string>

#include "RecentBooksStore.h"
#include "util/BookCacheUtils.h"

// Deletes a book from the SD card, as the file browser does: its reading cache, the file, and
// its Recent Books entry. False when the file could not be removed.
inline bool deleteBookFromDevice(const std::string& path) {
  LOG_INF("BOOK", "Deleting %s", path.c_str());
  clearBookCache(path);
  // A manga folder (panels.idx) is the book itself: its pages go with it.
  const bool mangaFolder = !FsHelpers::hasMatchaExtension(path) && manga::MangaBook::isMangaFolder(path);
  if (!(mangaFolder ? Storage.removeDir(path.c_str()) : Storage.remove(path.c_str()))) {
    LOG_ERR("BOOK", "Failed to delete %s", path.c_str());
    return false;
  }
  RECENT_BOOKS.removeUnder(path);
  return true;
}
