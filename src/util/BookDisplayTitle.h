#pragma once

#include <FsHelpers.h>
#include <I18n.h>

#include <string>

// The title a book shows by: a saved-translations book (<book>.translations.md) carries its
// original's title, so it gets the file browser's "[T]" tag in front to tell the two apart.
inline std::string bookDisplayTitle(const std::string& path, const std::string& title) {
  if (!FsHelpers::isTranslationSidecar(path)) return title;
  const char* tag = tr(STR_TRANSLATION_TAG);
  if (title.rfind(tag, 0) == 0) return title;
  return std::string(tag) + " " + title;
}
