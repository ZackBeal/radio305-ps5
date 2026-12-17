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

inline bool shouldEmit(LogLevel l) {
  return int(l) <= gLogLevelAtomic.load(std::memory_order_relaxed);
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

}  // namespace sr

#define SR_LOG(level, fmt, ...) \
  do { if (::sr::shouldEmit(level)) ::sr::logfBody(level, fmt, ##__VA_ARGS__); } while (0)
#define SR_LOGT(level, cooldownMs, fmt, ...) \
  do { if (!::sr::shouldEmit(level)) break; \
       static ::sr::ThrottleSlot _sr_slot_; \
       if (::sr::throttleOpen(_sr_slot_, cooldownMs)) ::sr::logfBody(level, fmt, ##__VA_ARGS__); \
  } while (0)
