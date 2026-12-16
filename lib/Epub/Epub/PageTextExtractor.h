#pragma once

#include <string>

struct VerticalPage;
class Page;

namespace PageTextExtractor {

// Extract plain UTF-8 text from a vertical page's glyph stream.
// Inserts newlines at paragraph boundaries. Skips rotated-run duplicate glyphs.
std::string fromVerticalPage(const VerticalPage& page, int fontStyle = -1);

// Extract plain UTF-8 text from a horizontal page's element tree.
std::string fromHorizontalPage(const Page& page);

// The page's text as Translate Page sends and saves it: one line per paragraph, words joined
// only where the script puts a space, vertical punctuation forms mapped back.
// `ruby`: furigana kept as <ruby>base<rt>reading</rt></ruby> (for the saved original); without
// it the readings are left out (what the translator reads).
std::string forTranslation(const VerticalPage& page, bool ruby = false);
std::string forTranslation(const Page& page, bool ruby = false);

}  // namespace PageTextExtractor
