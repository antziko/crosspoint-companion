#pragma once
#include <cstdint>
#include <string>

class GfxRenderer;

// Shared flashcard "card face" renderer: a bold centered word header (optional)
// plus the page-local excerpt with the word underlined in context, plus the
// chapter footer. Extracted from FlashcardReviewActivity so the review session
// and the deck-browser detail view draw one identical layout (CLAUDE.md dict
// rule: reuse over duplication; one copy keeps the binary small).
//
// When `showWord` is false (cloze front), the bold header is omitted and the
// word is white-boxed in the excerpt, leaving only its underline -- so front and
// reveal share one layout and the answer fills into place with no vertical jump.
namespace FlashcardCardFace {

// Render the card face into [contentTop, contentBottom) across [left, left + width).
// `lookupCount` draws a small "xN" beside the word when > 1 (and the word is shown);
// pass 1 (or 0) to omit it. With placeCount > 1 a row of dots above the footer shows which of the
// card's places (FlashcardDeck::placeCount) is on the face.
void render(GfxRenderer& renderer, int contentTop, int contentBottom, int left, int width, const std::string& word,
            const std::string& excerpt, const std::string& chapter, bool showWord, uint32_t lookupCount = 1,
            int placeIndex = 0, int placeCount = 1);

// True when (x, y) is within `slack` px of a word the last render() underlined in the excerpt.
bool underlinedWordAt(int x, int y, int slack);

}  // namespace FlashcardCardFace
