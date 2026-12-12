#pragma once
// Host-test stub for lib/SdDebugLog/SdDebugLog.h (device-only — writes to the SD
// card). FlashcardDeck uses SdDebugLog::log only for X3-readable diagnostics; on
// the host these are no-ops.
namespace SdDebugLog {
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
inline void log(const char*, const char* fmt, ...) {
  if (!getenv("FCD_LOG")) return;
  va_list a;
  va_start(a, fmt);
  vfprintf(stderr, fmt, a);
  fputc(10, stderr);
  va_end(a);
}
}  // namespace SdDebugLog
