// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 ZackBeal
#pragma once

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <functional>
#include <mutex>
#include <string>
#include <thread>

namespace sr {

// Progress counter, bumped only from the mixer sink thread's step() completion
// (see src/sink/native_sink.cpp). The writer thread never bumps it, so a sink
// wedge stops the counter and the heartbeat file goes stale -> sr-launch
// SIGKILLs and restarts us. Do NOT call from a watcher thread (quit watcher,
// writer itself): that would self-certify liveness.
inline std::atomic<uint64_t>& heartbeatCounter() {
  static std::atomic<uint64_t> counter{0};
  return counter;
}

inline void pulseSinkTick() { heartbeatCounter().fetch_add(1, std::memory_order_relaxed); }

inline uint64_t heartbeatValue() { return heartbeatCounter().load(std::memory_order_relaxed); }

// RAII: pulses on destruction, so the counter advances on every completed
// iteration even through early returns. Place one at the top of a tick body.
struct SinkTickScope {
  ~SinkTickScope() { pulseSinkTick(); }
};

enum class HeartbeatWriteResult { kWritten, kSkipped, kError };

// Persistent state for one heartbeat endpoint. Bundles everything the writer
// carries across beats so suppression/recovery can be tracked without piling
// more loose references onto writeHeartbeatIfAdvanced:
//   lastWritten   counter value of the last successful beat (0 = none yet)
//   lastErrorLog  time of the last emitted error line; `{}` = never logged
//   failureCount  failures suppressed since the last emitted error line
//   wasFailing    true between the first failure and the recovery log
struct HeartbeatState {
  uint64_t lastWritten = 0;
  std::chrono::steady_clock::time_point lastErrorLog{};
  unsigned failureCount = 0;
  bool wasFailing = false;
};

// One writer beat: write "ok\n" to `path` (atomically, via path + ".tmp") only
// when `current` differs from `state.lastWritten`. On error `lastWritten` is
// left unchanged (the next beat retries) and the error is reported through
// `logError` (logf when null) at most once per 60 s, tracked by
// `lastErrorLog` (`{}` means never logged yet); the error line carries the
// number of failures suppressed since the previous line. On the first success
// after a failure a single "writing again" line is emitted (Info level) and
// the failure state (lastErrorLog, failureCount, wasFailing) is reset. The
// happy path never logs.
HeartbeatWriteResult writeHeartbeatIfAdvanced(
    const std::string& path, uint64_t current, HeartbeatState& state,
    std::chrono::steady_clock::time_point now,
    const std::function<void(const std::string&)>& logError = nullptr);

// Background writer: beats every `interval`, exits when `stop()` is called or
// when the optional `running` flag (main's g_running) drops, and unlinks the
// heartbeat file on exit so a graceful stop leaves nothing stale behind.
class HeartbeatWriter {
 public:
  HeartbeatWriter() = default;
  ~HeartbeatWriter();
  HeartbeatWriter(const HeartbeatWriter&) = delete;
  HeartbeatWriter& operator=(const HeartbeatWriter&) = delete;

  // Starts the thread (restarting a previous one first). Returns false only
  // if the thread could not be spawned.
  bool start(std::string path, std::chrono::milliseconds interval = std::chrono::seconds(1),
             const std::atomic<bool>* running = nullptr,
             std::function<void(const std::string&)> logError = nullptr);
  void stop();  // signal + join + unlink; safe to call repeatedly

 private:
  void run();
  std::string path_;
  std::chrono::milliseconds interval_{std::chrono::seconds(1)};
  const std::atomic<bool>* running_ = nullptr;
  std::function<void(const std::string&)> logError_;
  HeartbeatState state_;
  std::atomic<bool> stop_{false};
  std::mutex stopMu_;
  std::condition_variable stopCv_;
  std::thread thread_;
};

// The payload's own writer (one per process). `running` may point at main's
// g_running: the writer then exits by itself when it drops.
bool startHeartbeatWriter(const std::string& path);
bool startHeartbeatWriter(const std::string& path, const std::atomic<bool>* running);
void stopHeartbeatWriter();

}  // namespace sr
