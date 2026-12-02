#pragma once

#include <cstdint>

// Last-step breadcrumbs for silent hangs: no panic, no watchdog (the idle-task check is off), no
// crash report. Each task writes the step it is on into RTC memory, which survives a reset, and
// the next boot logs what both were doing. One store per mark, no SD, no lock.
namespace HangTrace {

enum Task : uint8_t { Loop = 0, Render = 1 };

// Steps. Loop: main loop and word-select input. Render: render task and word-select render.
enum Step : uint16_t {
  LoopTop = 1,
  LoopActivity = 2,   // inside activityManager.loop()
  LoopIdle = 3,       // past activityManager.loop()
  DwsLoopNav = 10,    // word select: handleNavigation
  DwsLoopAuto = 11,   // word select: auto range settle/select
  DwsLoopRest = 12,   // word select: touch/confirm/back handling
  DwsLoopEdge = 13,   // word select: gloss page edge -> result
  DwsEnterEdge = 14,  // word select onEnter: gloss start at a page edge (carried-word skip)
  RenderWait = 20,    // render task idle, waiting for a request
  RenderRun = 21,     // render task inside an activity's render()
  DwsGloss = 30,      // word select render: updateGloss (SD peek)
  DwsDiff = 31,       // differential path
  DwsDiffDisplay = 32,
  DwsClear = 33,      // full path: clearScreen + controller overlay
  DwsPrewarm = 34,    // full path: scan + prewarm
  DwsPage = 35,       // full path: page->render
  DwsMarks = 36,      // full path: drawPageMarks
  DwsHighlight = 37,  // full path: highlight
  DwsGlossDraw = 38,  // full path: drawGloss + hints
  DwsDisplay = 39,    // full path: displayBuffer
  DwsDone = 40,
  // Inside updateGloss's peek.
  DwsGlossProbe = 41,      // book dictionary probe (+ dictionary forms)
  DwsGlossFallback = 42,   // fallback group sweep
  DwsGlossWarmToken = 43,  // font warm: the selected token
  DwsGlossWarmEntry = 44,  // font warm: the entry text
  DwsGlossWarmBold = 45,   // font warm: the bold reading
  DwsGlossCells = 46,      // planGlossCells
  DwsGlossFit = 47,        // DictGloss::fit
};

void mark(Task task, Step step);
// Copy the previous boot's breadcrumbs aside. Call first thing in setup(), before any task
// marks a step, or the report shows this boot's own crumbs.
void capturePreviousBoot();
// Log what capturePreviousBoot() saved (once, after SD logging is up).
void reportPreviousBoot();
// Main loop: SD-log a render step held for several seconds. A power-cycle wipes the RTC crumbs,
// so a hang the user ends that way is only on record if it was logged while it happened.
void pollLiveStall();
// PSRAM boards only (the 4 KB stack is internal heap the C3 cannot spare): a task that SD-logs a
// main-loop step held for several seconds, which pollLiveStall cannot do, running on that loop.
void startLoopWatch();

}  // namespace HangTrace
