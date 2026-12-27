// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 ZackBeal
#pragma once
#include <cstdarg>
#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <utility>

#include "log.hpp"

namespace sr {

// Persistent state dir. Credentials live here (chmod 600), never audio.
#ifdef SR_PS5
inline constexpr const char* kDataDir = "/data/radio305";
#else
inline constexpr const char* kDataDir = "./.radio305";
#endif

// Legacy `logf` always emits (never level-filtered). New code should use
// `logInfo`/`logWarn`/`logErr`/`logDbg` or `SR_LOG` macros for level-aware emission.
// Declared here with the printf attribute so existing format mistakes keep being caught.
void logf(const char* fmt, ...) __attribute__((format(printf, 1, 2)));

// Level wrappers: inline forward to logfLevel() when shouldEmit(level) or
// shouldCapture(level) is true. A call gated off by both skips formatting
// entirely and touches no mutex or file (only the relaxed atomic gate loads).
inline void logErr(const char* msg) {
  if (shouldEmit(LogLevel::Err) || shouldCapture(LogLevel::Err))
    logfLevel(LogLevel::Err, "%s", msg);
}
template <typename First, typename... Rest>
inline void logErr(const char* fmt, First&& first, Rest&&... rest) {
  if (shouldEmit(LogLevel::Err) || shouldCapture(LogLevel::Err))
    logfLevel(LogLevel::Err, fmt, std::forward<First>(first), std::forward<Rest>(rest)...);
}
inline void logWarn(const char* msg) {
  if (shouldEmit(LogLevel::Warn) || shouldCapture(LogLevel::Warn))
    logfLevel(LogLevel::Warn, "%s", msg);
}
template <typename First, typename... Rest>
inline void logWarn(const char* fmt, First&& first, Rest&&... rest) {
  if (shouldEmit(LogLevel::Warn) || shouldCapture(LogLevel::Warn))
    logfLevel(LogLevel::Warn, fmt, std::forward<First>(first), std::forward<Rest>(rest)...);
}
inline void logInfo(const char* msg) {
  if (shouldEmit(LogLevel::Info) || shouldCapture(LogLevel::Info))
    logfLevel(LogLevel::Info, "%s", msg);
}
template <typename First, typename... Rest>
inline void logInfo(const char* fmt, First&& first, Rest&&... rest) {
  if (shouldEmit(LogLevel::Info) || shouldCapture(LogLevel::Info))
    logfLevel(LogLevel::Info, fmt, std::forward<First>(first), std::forward<Rest>(rest)...);
}
inline void logDbg(const char* msg) {
  if (shouldEmit(LogLevel::Debug) || shouldCapture(LogLevel::Debug))
    logfLevel(LogLevel::Debug, "%s", msg);
}
template <typename First, typename... Rest>
inline void logDbg(const char* fmt, First&& first, Rest&&... rest) {
  if (shouldEmit(LogLevel::Debug) || shouldCapture(LogLevel::Debug))
    logfLevel(LogLevel::Debug, fmt, std::forward<First>(first), std::forward<Rest>(rest)...);
}

// Run tag shown in every log line (first 8 chars of the per-run token; empty
// clears it). Lock-free; call once after sr::beginRun.
void setLogRunToken(std::string_view token);

// Non-blocking SPSC log queue for routine logging on the sink thread: one bound
// producer thread enqueues messages with an enqueue-time monotonic timestamp;
// the consumer drains them with flushSinkLogs() (quit-watcher loop and, after
// it is joined, shutdown). If any other thread calls logSinkAsync() it falls
// back to synchronous logging instead, so the single-producer invariant holds.
inline constexpr size_t kSinkLogCapacity = 64;
void bindSinkLogProducerThread();
void unbindSinkLogProducerThread();
void logSinkAsync(LogLevel level, const char* fmt, ...) __attribute__((format(printf, 2, 3)));
size_t flushSinkLogs(size_t maxBatch = 16);
uint64_t sinkLogDroppedCount();
void resetSinkLogForTest();

// CLOCK_MONOTONIC in milliseconds: the clock for the TTL and the vitals ages.
uint64_t monotonicNowMs();

// Periodic vitals (about every 5 s): into the diagnostic ring only, never to
// the file or stderr. The line is copied (truncated to the ring entry size).
void recordRingVitals(const char* line);

// Incident dumps. requestIncidentDump() only copies the ring tail and the
// vitals into a static buffer and sets a pending flag: it never touches the
// disk, so it is safe from the WebSocket and sink threads. At most 3 are
// accepted per run; a request while one is still pending or being written is
// dropped. Returns true when accepted. flushPendingIncidentDump() writes the
// pending dump to <dataDir>/incidents/incident-<run>-<seq>.txt (O_NOFOLLOW,
// atomic rename) and keeps the newest 5 files. Returns true when a file was
// written. Call it from the 1 s quit-watcher thread only.
bool requestIncidentDump(const char* tag, const char* hangId, const char* vitalsSummary);
bool flushPendingIncidentDump(const std::string& dataDir);
// Test hook: clears the per-run cap, pending state and counters (the dump
// sequence number keeps increasing so filenames stay unique across resets).
void resetIncidentDumpStateForTest();

struct IncidentStats {
  uint32_t accepted = 0;  // requests that were copied into the dump buffer
  uint32_t dropped = 0;   // over the per-run cap, or while another dump was pending or written
  uint32_t written = 0;   // files that reached the disk
  uint32_t failed = 0;    // writes that failed (the pending dump is discarded)
};
IncidentStats incidentStats();

// One-shot debug escalation: pollDebugTtlFile() reads at most 256 bytes of
// `path` (O_NOFOLLOW, non-blocking, regular files only), unlinks it before it
// parses it, and accepts "ttl=<N>" (clamped to [60, 1800] seconds). The TTL is
// armed (gDebugUntilMs = nowMs + ttl * 1000) only when the unlink succeeded; if
// the unlink fails, a throttled warning is logged and nothing is armed.
// Malformed or oversized files are removed and ignored. tickDebugTtl() stores
// gCoarseNowMs and ends an expired window. Both log one INFO line per
// transition. nowMs must be sr::monotonicNowMs().
void pollDebugTtlFile(const std::string& path, uint64_t nowMs);
void tickDebugTtl(uint64_t nowMs);

// Best-effort resident set size (kB) and open descriptor count. On Linux they
// come from /proc/self; elsewhere the RSS is the getrusage peak and the count
// is -1. Each value is -1 when it cannot be read. Does not block. Returns 0
// when at least one value was read, -1 when neither was available.
int sampleProcResources(int64_t& rssKb, int& openFds);

void notify(const std::string& msg);  // PS5 toast; stderr on host
bool ensureDir(const char* path);
bool readFile(const std::string& path, std::string& out);
bool writeFilePrivate(const std::string& path, const std::string& data);

}  // namespace sr
