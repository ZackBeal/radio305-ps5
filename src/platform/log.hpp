// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 ZackBeal
#pragma once
#include <atomic>
#include <cstdarg>
#include <cstdint>

namespace sr {

enum class LogLevel : int { Err = 0, Warn = 1, Info = 2, Debug = 3 };

// Current minimum level; set by Config::clamp() from log_level=.
// Defined in platform.cpp, initialized to LogLevel::Info.
extern std::atomic<int> gLogLevelAtomic;

// One-shot Debug escalation from <kDataDir>/debug.txt (ttl=N): Debug lines are
// emitted while gCoarseNowMs < gDebugUntilMs. Both are monotonic milliseconds
// (sr::monotonicNowMs()); gDebugUntilMs == 0 means off. gCoarseNowMs is stored
// by sr::tickDebugTtl() once a second, so the gate never reads a clock itself.
// Defined in platform.cpp.
extern std::atomic<uint64_t> gDebugUntilMs;
extern std::atomic<uint64_t> gCoarseNowMs;

// Lowest-severity-number level kept in the in-memory diagnostic ring. Defaults to
// Debug (initialized to it in platform.cpp), so Debug lines enter the in-memory
// ring without being written to disk, and an incident dump has the suppressed
// detail too. Defined in platform.cpp.
extern std::atomic<int> gRingLevelAtomic;

// True when a line of this level reaches the log file and stderr. Debug also
// passes while the debug.txt TTL is active. Two relaxed loads, no syscall.
inline bool shouldEmit(LogLevel l) {
  if (int(l) <= gLogLevelAtomic.load(std::memory_order_relaxed)) return true;
  if (l != LogLevel::Debug) return false;
  const uint64_t until = gDebugUntilMs.load(std::memory_order_relaxed);
  return until != 0 && gCoarseNowMs.load(std::memory_order_relaxed) < until;
}

// True when a line of this level goes into the diagnostic ring (even if it is
// not written to disk). A gated-off line that is captured is still formatted.
inline bool shouldCapture(LogLevel l) {
  return int(l) <= gRingLevelAtomic.load(std::memory_order_relaxed);
}

// Per-call-site rate limiter for noisy log sites (L5-1). POD with no
// constructor logic, so a function-local static in a macro allocates nothing.
struct ThrottleSlot {
  std::atomic<uint64_t> lastEmitMs{0};
  std::atomic<uint32_t> suppressed{0};
};

// True when the gate opens (first call, or cooldownMs since it last opened);
// false counts one suppression. On true, the suppressed count is snapshotted
// and reset to 0, and the emitter appends "[+N suppressed in Ts]" when N > 0.
bool throttleOpen(ThrottleSlot& slot, uint32_t cooldownMs);

// Hand-off from throttleOpen() to the next logfBody() on the same thread:
// the macro has no other channel for the suppression count.
extern thread_local uint32_t gThrottleSuppressed;
extern thread_local uint32_t gThrottleWindowMs;

void logfBodyV(LogLevel level, const char* fmt, va_list ap);
void logfBody(LogLevel level, const char* fmt, ...) __attribute__((format(printf, 2, 3)));

// Gated level entry point: writes to the sinks when shouldEmit(level) and
// captures into the diagnostic ring when shouldCapture(level). When both are
// false it returns before touching any clock, mutex or file.
void logfLevel(LogLevel level, const char* fmt, ...) __attribute__((format(printf, 2, 3)));

}  // namespace sr

// Arguments are formatted only when the line is emitted or captured; a line
// whose shouldEmit and shouldCapture are both false skips formatting entirely
// and costs only the gate checks above. With the default gRingLevelAtomic
// (Debug), a Debug line is still formatted and captured into the in-memory ring
// when it is not written to disk or stderr.
#define SR_LOG(level, fmt, ...) \
  do { if (::sr::shouldEmit(level) || ::sr::shouldCapture(level)) ::sr::logfLevel(level, fmt, ##__VA_ARGS__); } while (0)
#define SR_LOGT(level, cooldownMs, fmt, ...) \
  do { if (!::sr::shouldEmit(level) && !::sr::shouldCapture(level)) break; \
       static ::sr::ThrottleSlot _sr_slot_; \
       if (::sr::throttleOpen(_sr_slot_, cooldownMs)) ::sr::logfLevel(level, fmt, ##__VA_ARGS__); \
  } while (0)
