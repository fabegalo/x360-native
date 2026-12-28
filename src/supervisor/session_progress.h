#pragma once
#include <chrono>
#include "child_process.h"

namespace x360n {
// A persistent frame can close before the next title starts. Only count a
// close after this child attached, and distinguish the host's own job teardown
// (TerminateJobObject(..., 1)) from a title that failed with the same code.
inline bool CleanTitleWindowClose(const ProcessResult& child, bool attached) {
  if (!attached || !child.launched || !child.launch_error.empty() ||
      child.timed_out || child.crash.captured || child.termination_signal != 0) return false;
  return child.exit_code == 0 || (child.cancelled && child.exit_code == 1);
}

// Only a burst of short-lived children consumes this budget. User sessions
// have no lifetime transition limit; a sustained run resets the watchdog.
// Measure child lifetime, not hashing/report I/O, which can hide a tight loop.
class SessionProgress {
 public:
  bool CanContinue(std::chrono::milliseconds child_lifetime) {
    if (child_lifetime >= std::chrono::seconds(1)) {
      rapid_transitions_ = 0;
      return true;
    }
    return ++rapid_transitions_ < 32;
  }
 private:
  unsigned rapid_transitions_ = 0;
};
}
