#pragma once

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <string_view>

// The punctuation word select leaves out of its token list (。、「」 — / ...), kept beside it so a
// flashcard excerpt can be joined with it again. Each gap is the text between two tokens, filed
// under the character index of the token after it; the page's trailing punctuation is filed under
// the token count. Fixed size: a page past the cap loses the rest of its punctuation, never words.
struct PunctGaps {
  static constexpr uint8_t kMaxGaps = 128;
  static constexpr uint16_t kPoolBytes = 512;

  void clear() {
    count_ = 0;
    used_ = 0;
  }

  // Punctuation `text` that precedes token `next` (indices only grow while a page is collected).
  void add(const int next, const char* text, const size_t len) {
    if (len == 0 || next < 0 || next > INT16_MAX || used_ + len > kPoolBytes) return;
    if (count_ > 0 && before_[count_ - 1] == next && off_[count_ - 1] + len_[count_ - 1] == used_ &&
        len_[count_ - 1] + len <= UINT8_MAX) {
      len_[count_ - 1] = static_cast<uint8_t>(len_[count_ - 1] + len);  // the same gap, contiguous
    } else {
      if (count_ >= kMaxGaps || len > UINT8_MAX) return;
      before_[count_] = static_cast<int16_t>(next);
      off_[count_] = used_;
      len_[count_] = static_cast<uint8_t>(len);
      count_++;
    }
    memcpy(pool_ + used_, text, len);
    used_ = static_cast<uint16_t>(used_ + len);
  }

  // The gap before token `next`, empty when there is none.
  std::string_view before(const int next) const {
    int lo = 0, hi = count_ - 1;
    while (lo <= hi) {
      const int mid = (lo + hi) / 2;
      if (before_[mid] == next) return {pool_ + off_[mid], len_[mid]};
      if (before_[mid] < next) {
        lo = mid + 1;
      } else {
        hi = mid - 1;
      }
    }
    return {};
  }

 private:
  int16_t before_[kMaxGaps] = {};
  uint16_t off_[kMaxGaps] = {};
  uint8_t len_[kMaxGaps] = {};
  uint8_t count_ = 0;
  uint16_t used_ = 0;
  char pool_[kPoolBytes] = {};
};
