#pragma once

#include <I18n.h>

#include "util/ReaderStatusBarConfig.h"

// Display names for status-bar slot items, in ReaderStatusBarItem order.
inline constexpr StrId kStatusBarItemNames[static_cast<int>(ReaderStatusBarItem::Count)] = {
    StrId::STR_SB_EMPTY,         StrId::STR_CLOCK,           StrId::STR_DATE,
    StrId::STR_SB_DATE_TIME,     StrId::STR_BATTERY,         StrId::STR_FRONTLIGHT,
    StrId::STR_CHAPTER_PAGE_COUNT, StrId::STR_SB_BOOK_PROGRESS, StrId::STR_SB_CHAPTER_PROGRESS,
    StrId::STR_SB_PRINTED_PAGE,  StrId::STR_SB_BOOK_TITLE,   StrId::STR_SB_CHAPTER_TITLE,
    StrId::STR_SB_PAGE_MARKS,    StrId::STR_SB_WIFI,
};

inline const char* statusBarItemName(const ReaderStatusBarItem item) {
  const int i = static_cast<int>(item);
  return I18N.get(kStatusBarItemNames[i < static_cast<int>(ReaderStatusBarItem::Count) ? i : 0]);
}
