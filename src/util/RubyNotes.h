#pragma once

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <string_view>

// The book's furigana for the words of one page, kept beside word select's token list so a
// flashcard excerpt can carry it. A group is a run of tokens (by character index, as PunctGaps
// files them) under one reading: the first token starts it, the ones the layout marks
// RUBY_CONTINUE extend it, appending their share of the reading when they carry one (vertical
// pages split a reading over its base characters). Fixed size: past the cap a page's later
// groups are dropped whole, never cut.
struct RubyNotes {
  static constexpr uint8_t kMaxGroups = 64;
  static constexpr uint16_t kPoolBytes = 512;

  void clear() {
    count_ = 0;
    used_ = 0;
  }
  bool empty() const { return count_ == 0; }

  // Token `idx` carries reading `text` (may be empty); `continues` when it extends the group
  // before it. Indices only grow while a page is collected.
  void add(const int idx, const char* text, const size_t len, const bool continues) {
    if (idx < 0 || idx > INT16_MAX) return;
    if (continues) {
      if (count_ == 0 || last_[count_ - 1] != idx - 1) return;  // the page starts mid-group
      if (len > 0) {
        const int g = count_ - 1;
        if (off_[g] + len_[g] != used_ || used_ + len > kPoolBytes || len_[g] + len > UINT8_MAX) {
          used_ = off_[g];  // no room for the rest of its reading: drop the group
          count_--;
          return;
        }
        memcpy(pool_ + used_, text, len);
        used_ = static_cast<uint16_t>(used_ + len);
        len_[g] = static_cast<uint8_t>(len_[g] + len);
      }
      last_[count_ - 1] = static_cast<int16_t>(idx);
      return;
    }
    if (len == 0 || len > UINT8_MAX || count_ >= kMaxGroups || used_ + len > kPoolBytes) return;
    first_[count_] = static_cast<int16_t>(idx);
    last_[count_] = static_cast<int16_t>(idx);
    off_[count_] = used_;
    len_[count_] = static_cast<uint8_t>(len);
    memcpy(pool_ + used_, text, len);
    used_ = static_cast<uint16_t>(used_ + len);
    count_++;
  }

  // The group starting at token `idx`, or -1.
  int startingAt(const int idx) const {
    int lo = 0, hi = count_ - 1;
    while (lo <= hi) {
      const int mid = (lo + hi) / 2;
      if (first_[mid] == idx) return mid;
      if (first_[mid] < idx) {
        lo = mid + 1;
      } else {
        hi = mid - 1;
      }
    }
    return -1;
  }
  // Some group covers a token in [lo, hi].
  bool touches(const int lo, const int hi) const {
    for (int g = 0; g < count_; g++) {
      if (first_[g] <= hi && last_[g] >= lo) return true;
      if (first_[g] > hi) break;
    }
    return false;
  }
  int lastOf(const int g) const { return last_[g]; }
  std::string_view reading(const int g) const { return {pool_ + off_[g], len_[g]}; }

 private:
  int16_t first_[kMaxGroups] = {};
  int16_t last_[kMaxGroups] = {};
  uint16_t off_[kMaxGroups] = {};
  uint8_t len_[kMaxGroups] = {};
  uint8_t count_ = 0;
  uint16_t used_ = 0;
  char pool_[kPoolBytes] = {};
};
