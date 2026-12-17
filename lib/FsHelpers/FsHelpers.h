#pragma once
#include <WString.h>

#include <string>
#include <string_view>
#include <vector>

namespace FsHelpers {

std::string decodeUriEscapes(const std::string& path);

std::string normalisePath(const std::string& path);

// Numeric-aware, case-insensitive comparison ("2" < "10"). Returns true when str1 orders
// before str2. Same ordering sortFileList applies within the file/directory groups.
bool naturalLess(const std::string& str1, const std::string& str2);

// Natural, case-insensitive ordering with directories ("name/") first, then naturalLess.
// Exposed so callers holding richer entries (name + metadata) can sort by name without
// duplicating this logic.
bool naturalFileLess(const std::string& str1, const std::string& str2);

void sortFileList(std::vector<std::string>& strs);

/**
 * Check if the given filename ends with the specified extension (case-insensitive).
 */
bool checkFileExtension(std::string_view fileName, const char* extension);
inline bool checkFileExtension(const String& fileName, const char* extension) {
  return checkFileExtension(std::string_view{fileName.c_str(), fileName.length()}, extension);
}

// Check for either .jpg or .jpeg extension (case-insensitive)
bool hasJpgExtension(std::string_view fileName);
inline bool hasJpgExtension(const String& fileName) {
  return hasJpgExtension(std::string_view{fileName.c_str(), fileName.length()});
}

// Check for .png extension (case-insensitive)
bool hasPngExtension(std::string_view fileName);
inline bool hasPngExtension(const String& fileName) {
  return hasPngExtension(std::string_view{fileName.c_str(), fileName.length()});
}

// Check for .bmp extension (case-insensitive)
bool hasBmpExtension(std::string_view fileName);

// True if the path is a "kept" sleep wallpaper, i.e. ends with ".keep.bmp"
// (case-insensitive). Kept images stay in the sleep rotation but the on-wake
// review prompt skips them — the user already decided to keep them.
bool isKeptSleepImage(std::string_view fileName);

// Check for .gif extension (case-insensitive)
bool hasGifExtension(std::string_view fileName);
inline bool hasGifExtension(const String& fileName) {
  return hasGifExtension(std::string_view{fileName.c_str(), fileName.length()});
}

// Check for .epub extension (case-insensitive)
bool hasEpubExtension(std::string_view fileName);
inline bool hasEpubExtension(const String& fileName) {
  return hasEpubExtension(std::string_view{fileName.c_str(), fileName.length()});
}

// Check for either .xtc or .xtch extension (case-insensitive)
bool hasXtcExtension(std::string_view fileName);

// Check for .matcha extension (case-insensitive): a manga volume packed into one file.
bool hasMatchaExtension(std::string_view fileName);

// A .matcha volume is the same book as the folder it was packed from: progress and bookmarks key
// it as that folder. Returns the path without ".matcha"; any other path unchanged.
std::string_view stripMatchaExtension(std::string_view path);

// Check for .txt extension (case-insensitive)
bool hasTxtExtension(std::string_view fileName);
inline bool hasTxtExtension(const String& fileName) {
  return hasTxtExtension(std::string_view{fileName.c_str(), fileName.length()});
}

// Check for .md extension (case-insensitive)
bool hasMarkdownExtension(std::string_view fileName);
// <book>.translations.md: a book's saved page translations (PageTranslationStore). Readable as a
// book, but never picked as the next one.
bool isTranslationSidecar(std::string_view fileName);

// .txt or .md: plain-text books converted into XHTML parts and read through Epub.
bool hasTextBookExtension(std::string_view fileName);
// Everything the Epub class opens: .epub plus the text books.
bool hasReflowableBookExtension(std::string_view fileName);
inline bool hasReflowableBookExtension(const String& fileName) {
  return hasReflowableBookExtension(std::string_view{fileName.c_str(), fileName.length()});
}

// Check for .css extension (case-insensitive)
bool hasCssExtension(std::string_view fileName);
inline bool hasCssExtension(const String& fileName) {
  return hasCssExtension(std::string_view{fileName.c_str(), fileName.length()});
}
std::string extractFolderPath(const std::string& filePath);
std::string getFileNameWithoutExtension(std::string_view filePath);

// Rejects an empty component, one containing '/' or '\', or the exact components
// "." and "..", so a single filename/folder-name argument can never be used to
// escape the directory it is placed into. Names like "volume..2.epub" or
// "notes...txt" that merely contain ".." are accepted.
bool isSafePathComponent(std::string_view name);
inline bool isSafePathComponent(const String& name) {
  return isSafePathComponent(std::string_view{name.c_str(), name.length()});
}

/**
 * Sanitize a filename/path component for FAT32 in a caller-provided buffer.
 * Replaces invalid path characters, spaces, and control characters with '-'.
 */
void sanitizePathComponentForFat32(const char* input, char* output, size_t maxLen);

}  // namespace FsHelpers
