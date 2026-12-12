#pragma once

#include <cstdint>
#include <string>
#include <vector>

// Word class conditions for deinflection rule chaining.
// A rule applies only when the input word's condition matches condIn,
// and the output candidate gets condOut for further chaining.
enum class WordCondition : uint8_t {
  V1 = 0,     // ichidan verb (食べる)
  V5 = 1,     // godan verb (書く)
  VS = 2,     // suru verb (する)
  VK = 3,     // kuru verb (来る)
  ADJ_I = 4,  // i-adjective (美しい)
  DICT = 5,   // any dictionary form (terminal)
  STEM = 6,   // a bare て/で/く form between rules: continued like DICT, never looked up itself
};

struct DeinflectionCandidate {
  std::string text;
  WordCondition condition;
  int16_t parent = -1;  // index of the candidate this one was derived from; -1 for the surface
  uint16_t rule = 0;    // rule that derived it from parent
};

// Given a surface-form string, returns plausible dictionary-form candidates
// by applying Japanese conjugation rules (verb/adjective suffix stripping).
// Rules are linguistic facts reimplemented independently; see Yomitan's
// deinflection engine for the reference behavior specification.
class Deinflector {
 public:
  static std::vector<DeinflectionCandidate> deinflect(const std::string& surface);

  // Writes the forms that turn results[idx] back into the surface, innermost first, joined by
  // " · " ("negative · past" for 食べなかった -> 食べる). Empty for the surface itself.
  static void describe(const std::vector<DeinflectionCandidate>& results, size_t idx, char* out, size_t cap);
};
