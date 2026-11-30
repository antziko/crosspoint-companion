#pragma once

#include <Arduino.h>

class MappedInputManager;

// TEMPORARY diagnostic for missed swipes on touch boards. Touch is sampled only when the main
// loop calls update(), so this logs (SD, tag TDG):
//   - every main-loop gap of 100 ms or more, with the slow steps that filled it;
//   - every contact: frames sampled while down, the longest gap inside it, held time, travel,
//     and whether it decoded as a swipe or tap;
//   - every page turn the reader takes from touch.
// Remove once the cause is fixed.
namespace TouchDiag {

// Right after mappedInputManager.update() in the main loop.
void frame(const MappedInputManager& input, const char* activityName);
// Records a step of `ms` that ran on the main task, when it is long enough to matter.
void slowStep(const char* name, unsigned long ms);
void pageTurn(bool next);

// Times its own scope as one step.
class Scope {
 public:
  explicit Scope(const char* name) : name_(name), start_(millis()) {}
  ~Scope() { slowStep(name_, millis() - start_); }
  Scope(const Scope&) = delete;
  Scope& operator=(const Scope&) = delete;

 private:
  const char* name_;
  unsigned long start_;
};

}  // namespace TouchDiag
