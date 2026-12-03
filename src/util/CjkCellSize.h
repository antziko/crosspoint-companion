#pragma once

// Size of an enlarged CJK character (the inline gloss box's cells and band, the flashcard
// headword). Sized by INK, not by font: kCjkCellInk is 中's ink height, so the character is the
// same size in every book whatever the dictionary font's family or point size. 66 px is an 11pt
// GB face at 3x, the size the X4 Pro box was tuned with.
namespace CjkCellSize {
inline constexpr int kInk = 66;
// Smallest a TTF character is drawn before the layout gives up on it; a replicated font stops at 2x.
inline constexpr int kMinInk = 40;
// Replication ceiling for a non-TTF face (drawGlyphScaled).
inline constexpr int kMaxScale = 3;
}  // namespace CjkCellSize
