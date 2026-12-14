#pragma once

#include <GfxRenderer.h>

#include <algorithm>
#include <string>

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

  // A floating row instead of the bottom strip, for a bar drawn beside what it acts on: boxes sized
  // to their labels, centred on centerX but kept inside [minX, maxX), top edge at y. Shares one
  // width when the labels do not fit side by side. Active on any board (the front buttons can
  // focus it, see draw's `focus`).
  void layoutRow(const GfxRenderer& renderer, const int fontId, const char* const* labels, const int count, const int y,
                 const int centerX, const int minX, const int maxX) {
    count_ = std::clamp(count, 0, kMaxButtons);
    if (count_ == 0) {
      height_ = 0;
      return;
    }
    height_ = rowHeight(renderer, fontId);
    bottomMargin_ = 0;
    int widths[kMaxButtons];
    int total = kRowGap * (count_ - 1);
    for (int i = 0; i < count_; i++) {
      widths[i] = renderer.getTextWidth(fontId, labels[i] ? labels[i] : "") + kRowPaddingX * 2;
      total += widths[i];
    }
    const int avail = std::max(1, maxX - minX);
    if (total > avail) {
      const int w = std::max(1, (avail - kRowGap * (count_ - 1)) / count_);
      for (int i = 0; i < count_; i++) widths[i] = w;
      total = w * count_ + kRowGap * (count_ - 1);
    }
    int x = std::clamp(centerX - total / 2, minX, std::max(minX, maxX - total));
    for (int i = 0; i < count_; i++) {
      buttons_[i] = {x, y, widths[i], height_};
      x += widths[i] + kRowGap;
    }
  }
  static int rowHeight(const GfxRenderer& renderer, const int fontId) {
    return renderer.getLineHeight(fontId) + kRowPaddingY * 2;
  }
  // The rect every button lies in (meaningful once laid out and active).
  void bounds(int& x, int& y, int& w, int& h) const {
    if (count_ == 0) {
      x = y = w = h = 0;
      return;
    }
    x = buttons_[0].x;
    y = buttons_[0].y;
    w = buttons_[count_ - 1].x + buttons_[count_ - 1].w - x;
    h = height_;
  }
  // Forget a press in progress (the screen under the bar was repainted, or the bar moved).
  void resetPress() const { press_.reset(); }

  // Total vertical space the bar occupies, including its bottom margin. 0 when inert.
  int reservedHeight() const { return count_ > 0 ? height_ + bottomMargin_ : 0; }
  bool active() const { return count_ > 0; }

  // `labels` must hold at least the count passed to layout(). All buttons draw outlined; the one
  // under a finger draws filled. The label pointers are kept for that feedback in poll(), so they
  // must outlive the screen (I18N strings and members do).
  // `focus` draws that button filled as well (the front buttons' choice), -1 for none.
  void draw(const GfxRenderer& renderer, const int fontId, const char* const* labels, const int focus = -1) const {
    for (int i = 0; i < count_; i++) lastLabels_[i] = labels[i];
    lastFontId_ = fontId;
    drawn_ = true;
    drawButtons(renderer, fontId, labels, press_.pressed() >= 0 ? press_.pressed() : focus);
  }

  // The button tapped this frame, or -1. Call every loop() frame the bar is shown: a button fills
  // while a finger rests on it (ButtonPress) and the tap is reported when the finger lifts there.
  // The action that follows repaints the screen. Not for screens showing a grayscale image: use
  // hitIndex there.
  // With `held`, a hold on a button is reported too (*held set true), for an action that then
  // skips its confirmation.
  int poll(const GfxRenderer& renderer, const MappedInputManager& input, bool* held = nullptr) const {
    if (held) *held = false;
    if (count_ == 0) return -1;
    const ButtonPress::Result r = press_.poll(input, &hitThunk, this, held != nullptr);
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
      case ButtonPress::Event::Held:
        *held = true;  // drawn pressed already: the action repaints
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
  static constexpr int kLabelInset = 4;  // px kept clear between a label and its outline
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
    const int textY = y + (h - renderer.getLineHeight(fontId)) / 2;
    const int room = w - 2 * kLabelInset;
    const int textWidth = renderer.getTextWidth(fontId, label);
    if (textWidth > room) {
      // A label wider than its button (a long translation) ends in "…" rather than spilling
      // onto the next one.
      const std::string cut = renderer.truncatedText(fontId, label, room);
      renderer.drawText(fontId, x + (w - renderer.getTextWidth(fontId, cut.c_str())) / 2, textY, cut.c_str(), !filled);
      return;
    }
    renderer.drawText(fontId, x + (w - textWidth) / 2, textY, label, !filled);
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
    // displayFastWindow keeps the X3's guarded window and is a FAST paint elsewhere.
    renderer.displayFastWindow(first.x, first.y, last.x + last.w - first.x, first.h);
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
  // The floating row (layoutRow): tighter, as it sits over page text.
  static constexpr int kRowPaddingY = 8;
  static constexpr int kRowPaddingX = 14;
  static constexpr int kRowGap = 8;

  Button buttons_[kMaxButtons];
  // What draw() last showed, for the tap feedback.
  mutable const char* lastLabels_[kMaxButtons] = {};
  mutable int lastFontId_ = 0;
  mutable bool drawn_ = false;
  mutable ButtonPress press_;
  int count_ = 0;
  int height_ = 0;
};
