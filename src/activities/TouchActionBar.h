#pragma once

#include <GfxRenderer.h>

#include <algorithm>

#include "activities/RenderLock.h"
#include "activities/TapFeedback.h"
#include "components/UITheme.h"

// Bottom-anchored on-screen buttons for the prompt screens.
//
// BaseTheme::drawButtonHints early-returns on touch boards, so a screen whose only
// controls are the front-button hint strip shows its text and an empty strip — and the
// X4 Pro wires no front buttons at all, which leaves such a screen with no way to
// answer. These screens draw their own buttons instead, in the arrangement
// ConfirmationActivity and the FUI dialogs already use: equal boxes spread across the
// content width, the primary one filled.
//
// Inert on button boards: layout() with a false `enabled` leaves height() at 0 and
// hitAt() returning -1, so callers need no board conditionals of their own beyond the
// one they pass in.
class TouchActionBar {
 public:
  static constexpr int kMaxButtons = 4;

  // Reserve the strip. `enabled` is the caller's touch check; fontId sizes the boxes to
  // one line of that font. Call from onEnter(), before the text wrap budget is worked
  // out, so height() can be subtracted from it.
  void layout(const GfxRenderer& renderer, const bool enabled, const int fontId, const int count) {
    count_ = (enabled && count > 0) ? std::min(count, kMaxButtons) : 0;
    if (count_ == 0) {
      height_ = 0;
      return;
    }
    height_ = renderer.getLineHeight(fontId) + kPaddingY * 2;
    const auto& metrics = UITheme::getInstance().getMetrics();
    const int screenWidth = renderer.getScreenWidth();
    // Clear of the bezel as well, in this rotation (EEGO A4: 24 px on the top glass edge).
    int bezelTop = 0, bezelRight = 0, bezelBottom = 0, bezelLeft = 0;
    renderer.getOrientedViewableTRBL(&bezelTop, &bezelRight, &bezelBottom, &bezelLeft);
    const int sideInset = std::max(kMargin, metrics.contentSidePadding);
    const int left = std::max(sideInset, bezelLeft);
    const int right = std::max(sideInset, bezelRight);
    const int gaps = kGap * (count_ - 1);
    const int width = std::max(1, (screenWidth - left - right - gaps) / count_);
    bottomMargin_ = std::max(kMargin, bezelBottom);
    const int y = renderer.getScreenHeight() - bottomMargin_ - height_;
    for (int i = 0; i < count_; i++) {
      buttons_[i] = {left + i * (width + kGap), y, width, height_};
    }
    // The last box absorbs the rounding remainder so the row ends flush with the inset.
    buttons_[count_ - 1].w = screenWidth - right - buttons_[count_ - 1].x;
  }

  // Total vertical space the bar occupies, including its bottom margin. 0 when inert.
  int reservedHeight() const { return count_ > 0 ? height_ + bottomMargin_ : 0; }
  bool active() const { return count_ > 0; }

  // `labels` must hold at least the count passed to layout(). All buttons draw outlined; the one
  // under a finger draws filled. The label pointers are kept for that feedback in poll(), so they
  // must outlive the screen (I18N strings and members do).
  void draw(const GfxRenderer& renderer, const int fontId, const char* const* labels) const {
    for (int i = 0; i < count_; i++) lastLabels_[i] = labels[i];
    lastFontId_ = fontId;
    drawn_ = true;
    drawButtons(renderer, fontId, labels, press_.pressed());
  }

  // The button tapped this frame, or -1. Call every loop() frame the bar is shown: a button fills
  // while a finger rests on it (ButtonPress) and the tap is reported when the finger lifts there.
  // The action that follows repaints the screen. Not for screens showing a grayscale image: use
  // hitIndex there.
  int poll(const GfxRenderer& renderer, const MappedInputManager& input) const {
    if (count_ == 0) return -1;
    const ButtonPress::Result r = press_.poll(input, &hitThunk, this);
    switch (r.event) {
      case ButtonPress::Event::Pressed:
        paint(renderer, r.index);
        return -1;
      case ButtonPress::Event::Released:
        paint(renderer, -1);
        return -1;
      case ButtonPress::Event::Tapped:
        if (!r.shownPressed) paint(renderer, r.index);
        return r.index;
      case ButtonPress::Event::None:
        break;
    }
    return -1;
  }

  // The button containing (x, y), or -1, without any feedback.
  int hitIndex(const int x, const int y) const {
    for (int i = 0; i < count_; i++) {
      const Button& b = buttons_[i];
      if (x >= b.x && x < b.x + b.w && y >= b.y && y < b.y + b.h) return i;
    }
    return -1;
  }

  // One button in the shared look: outlined on a white ground, or filled with white text (the tap
  // feedback). For screens that lay their own buttons out (FlashcardReviewActivity's four).
  static void drawButton(const GfxRenderer& renderer, const int fontId, const int x, const int y, const int w,
                         const int h, const char* label, const bool filled) {
    const int radius = UITheme::getInstance().getMetrics().controlRadius;
    if (filled) {
      if (radius > 0) {
        renderer.fillRoundedRect(x, y, w, h, radius, Color::Black);
      } else {
        renderer.fillRect(x, y, w, h, true);
      }
    } else if (radius > 0) {
      // White ground under the outline, not just the outline. The bar is drawn over
      // whatever the screen already holds, and on the sleep-image review that is a
      // full-bleed photo -- a hairline box and black text on a dark or busy picture is
      // unreadable. A no-op on the prompt screens, which are white there already.
      renderer.fillRoundedRect(x, y, w, h, radius, Color::White);
      renderer.drawRoundedRect(x, y, w, h, 1, radius, true);
    } else {
      renderer.fillRect(x, y, w, h, false);
      renderer.drawRect(x, y, w, h);
    }
    if (!label) label = "";
    const int textWidth = renderer.getTextWidth(fontId, label);
    renderer.drawText(fontId, x + (w - textWidth) / 2, y + (h - renderer.getLineHeight(fontId)) / 2, label, !filled);
  }

 private:
  static int hitThunk(const void* self, const int x, const int y) {
    return static_cast<const TouchActionBar*>(self)->hitIndex(x, y);
  }

  void paint(const GfxRenderer& renderer, const int filled) const {
    if (!drawn_) return;
    RenderLock lock;
    drawButtons(renderer, lastFontId_, lastLabels_, filled);
    const Button& first = buttons_[0];
    const Button& last = buttons_[count_ - 1];
    renderer.displayWindowRegion(first.x, first.y, last.x + last.w - first.x, first.h);
  }

  void drawButtons(const GfxRenderer& renderer, const int fontId, const char* const* labels,
                   const int primaryIndex) const {
    for (int i = 0; i < count_; i++) {
      const Button& b = buttons_[i];
      drawButton(renderer, fontId, b.x, b.y, b.w, b.h, labels[i], i == primaryIndex);
    }
  }

  struct Button {
    int x = 0;
    int y = 0;
    int w = 0;
    int h = 0;
  };

  static constexpr int kMargin = 20;
  int bottomMargin_ = kMargin;  // kMargin, or the bezel when that is deeper
  static constexpr int kGap = 20;
  // Finger-sized without being tall: one line of text plus this above and below.
  static constexpr int kPaddingY = 12;

  Button buttons_[kMaxButtons];
  // What draw() last showed, for the tap feedback.
  mutable const char* lastLabels_[kMaxButtons] = {};
  mutable int lastFontId_ = 0;
  mutable bool drawn_ = false;
  mutable ButtonPress press_;
  int count_ = 0;
  int height_ = 0;
};
