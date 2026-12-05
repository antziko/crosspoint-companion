#pragma once

#include <cstdint>
#include <string>
#include <vector>

#include "util/PageTranslationIndex.h"

// What a saved translation needs to know about its page. Built by the reader; carried through
// the translation screen's silent restart in the stash's first line.
struct PageTranslationAnchor {
  page_translation::Entry range;
  uint16_t page = 0;  // 1-based, in the layout it was translated in
  uint16_t pageCount = 0;
  uint8_t percent = 0;  // through the book
  bool vertical = false;
  std::string chapter;
  std::string bookPath;
  std::string cachePath;
  std::string bookTitle;
  std::string bookAuthor;
  std::string language;  // the book's (BCP 47); empty = guessed from the text
  // When and by which model it was translated: set once the reply arrives (0 = clock not set).
  uint32_t savedAt = 0;
  std::string model;
  bool numbered = false;            // the translation numbers the sentences numberSentences marks
  std::vector<std::string> images;  // the page's images copied beside the Markdown, relative to it

  bool valid() const { return !bookPath.empty() && !cachePath.empty(); }
  // One line (no newline) for the restart stash; parseStashLine reverses it.
  std::string toStashLine() const;
  // Splits a stash into its anchor and text. A stash without the anchor line (an older build's)
  // leaves `out` invalid and `text` as it was.
  static bool takeFromStash(std::string& text, PageTranslationAnchor& out);
};

// What a saved view shows about the entries it read: the newest one's time and model.
struct SavedTranslationInfo {
  bool incomplete = false;  // any entry shown is an incomplete translation
  uint32_t savedAt = 0;
  char model[40] = "";
};

// Saved page translations of one book: <book>.translations.md beside the book (read on a PC),
// with its entry ranges cached in <book cache>/xlat.idx for the reader's status-bar mark.
class PageTranslationStore {
 public:
  // Reads the index, rebuilding it from the Markdown when the file's size no longer matches.
  void load(const std::string& bookPath, const std::string& cachePath);
  void clear() { entries_.clear(); }
  bool empty() const { return entries_.empty(); }
  page_translation::Coverage coverage(uint16_t spine, uint32_t a, uint32_t b) const {
    return page_translation::coverage(entries_, spine, a, b);
  }
  bool anyIncomplete(uint16_t spine, uint32_t a, uint32_t b) const {
    return page_translation::anyIncomplete(entries_, spine, a, b);
  }

  static std::string mdPathFor(const std::string& bookPath);
  // The book a translation was made from, or a book's translation: whichever exists, else "".
  static std::string companionPath(const std::string& path);
  // Files the translation in reading order (anchor.range.incomplete marks a cut-off one). Entries
  // inside its range (an earlier translation of the same page) are replaced.
  // Rewrites a file saved in an earlier format (sentence marks, headings) in the current one.
  // False when it needed nothing or could not be rewritten.
  static bool upgrade(const std::string& bookPath, const std::string& cachePath, const std::string& title,
                      const std::string& author, const std::string& lang);
  static bool save(const PageTranslationAnchor& anchor, const std::string& original, const std::string& translated);
  // The saved entries overlapping [a, b), in order. `original` is their source text, joined.
  static bool readOverlapping(const std::string& bookPath, uint16_t spine, uint32_t a, uint32_t b,
                              std::string& original, std::string& translated, SavedTranslationInfo& info);

 private:
  std::vector<page_translation::Entry> entries_;
};
