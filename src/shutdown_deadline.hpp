// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 ZackBeal
#pragma once

#include <chrono>
#include <condition_variable>
#include <mutex>
#include <string>
#include <thread>

#include "stop_intent.h"

namespace sr {

// Where the radio core publishes its stop intent (see tools/sr-launch/launch.c).
inline constexpr const char* kStopIntentPath = "/data/radio305/stop-intent";
// Exit code when the deadline thread ends a wedged shutdown. Distinctive so
// logs/supervisors can tell a deadline exit from a crash.
inline constexpr int kShutdownDeadlineExitCode = 124;
inline constexpr std::chrono::milliseconds kDefaultShutdownBudget{5000};

// One run's identity: pid + 32-hex-char random token (src/stop_intent.h grammar).
using RunIdentity = sr_stop_intent_t;

// Random per-run identity for getpid(). False (identity zeroed) when the OS
// random source fails: never fall back to a predictable token.
bool makeRunIdentity(RunIdentity& out);

// Fresh-startup publication: drops any stale stop-intent (and its temp file)
// BEFORE publishing the new PID file ("<pid> <token>\n", temp+rename), so a
// previous run's intent can never match this run. False if the token cannot
// be made or the PID file cannot be written: main() then fails closed
// (refuses to start) rather than falling back to a legacy PID-only file,
// whose deadline exits sr-launch would misread as crashes.
bool beginRun(const std::string& pidPath, const std::string& intentPath, RunIdentity& out);

// Atomically publish "<pid> <token>\n" to the intent path (temp+rename):
// readers see the old file or the complete new one, never a torn write.
bool publishStopIntent(const std::string& intentPath, const RunIdentity& run);

// Remove the PID/intent files, but only the ones that still parse as this
// run (pid AND token): a newer run's files are left alone. False when a
// present file was left behind (mismatched, malformed or unreadable).
bool clearRunFiles(const std::string& pidPath, const std::string& intentPath,
                   const RunIdentity& run);

// Ordinary userspace shutdown deadline.
//
// A prestarted, independent thread; arm() gives cleanup one monotonic budget
// (5 s in production). On expiry the thread calls _exit(124) directly: NO
// I/O, logging, cleanup, destructors or joins on that path, so it cannot hang
// on the very locks/files cleanup may be stuck on. Because _exit skips the
// PID-file removal, the caller must arm() and request the stop BEFORE
// publishing the stop-intent (and before any I/O or logging beyond
// observing the quit file), consuming that quit file only after
// publication succeeds. The retained PID file plus the published intent
// then let sr-launch tell this deliberate stop from a crash.
//
// Lifetime: mu_ guards the worker-visible state (started_/stopRequested_/
// armed_/deadline_/thread_); the separate lifecycleMu_ serializes the whole
// start/stop/arm lifecycle, and stop() holds it across the join. That closes
// the race where a concurrent start() cleared stopRequested_ before the old
// worker observed it, leaving stop() joining a thread that would wait
// forever: startLocked() may only clear stopRequested_ once no worker is
// running (never started, or stopLocked() has joined the old one). Lock
// order is always lifecycleMu_ -> mu_; the worker (run()) takes only mu_, and
// stopLocked() releases mu_ before joining, so the worker can lock mu_,
// observe stopRequested_ and exit while the join is in progress: no deadlock.
// arm() is idempotent (later calls do not extend the deadline) and
// auto-starts the thread; disarm() cancels only the pending budget
// (armed_ only: it never clears stopRequested_, starts, or joins, so it is
// safe and non-blocking during a stop's join and a pending stop still wins)
// but keeps the thread prestarted for a possible re-arm; stop() cancels and
// joins (idempotent, restartable via start()/arm()). Call stop() only after
// owned cleanup has finished: a deadline expiring in the disarm race still
// _exits, which the stop-intent makes deliberate rather than a crash.
class ShutdownDeadline {
 public:
  explicit ShutdownDeadline(std::chrono::milliseconds budget = kDefaultShutdownBudget);
  ~ShutdownDeadline();
  ShutdownDeadline(const ShutdownDeadline&) = delete;
  ShutdownDeadline& operator=(const ShutdownDeadline&) = delete;

  bool start();  // spawn the thread now; true if running (or already was)
  bool arm();    // start the budget once; false only if the thread cannot spawn
  void disarm(); // cancel the pending budget, keep the thread
  void stop();   // cancel + signal + join; safe repeatedly
  bool armed() const;

 private:
  void run();
  // Both require lifecycleMu_ held (taken by start()/arm()/stop()).
  bool startLocked();
  void stopLocked();

  const std::chrono::milliseconds budget_;
  mutable std::mutex lifecycleMu_;  // serializes start/stop/arm across joins
  mutable std::mutex mu_;           // worker-visible state; worker takes only this
  std::condition_variable cv_;
  std::thread thread_;
  bool started_ = false;
  bool stopRequested_ = false;
  bool armed_ = false;
  std::chrono::steady_clock::time_point deadline_{};
};

}  // namespace sr
