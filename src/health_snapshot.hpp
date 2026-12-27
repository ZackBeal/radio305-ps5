// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 ZackBeal
#pragma once
// On-console diagnostic snapshot (L5-10): /data/radio305/health.txt, one small
// bounded file a maintainer can ask for in a GitHub issue instead of four MiB
// of logs. Producers only store scalars (no I/O, safe from the 0.3 s audio sink
// thread): the sink note uses a lock-free seqlock, the rest a mutex; a
// dedicated thread formats the whole schema and publishes it atomically every
// 60 s. Redaction is on by default: with
// health_tracks=0 only track=yes/no is written, never a title or artist.
#include <atomic>
#include <chrono>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <thread>

namespace sr {

enum class Component { Soloist, Http, Dlna, AirPlay, Mixer, Covers, Config, Fs };
const char* componentName(Component c);

enum class MixerHealth : uint8_t { Off, Standby, Installed };
const char* mixerHealthName(MixerHealth m);  // "off" | "standby" | "installed"

// Snapshot of the mixer-side state, published from the NativeSink 5 s tick.
struct SinkNote {
  uint32_t stationHash = 0;
  int soundId = -1;
  MixerHealth mixer = MixerHealth::Off;
  uint64_t block = 0;
  uint32_t ticks5s = 0;
  double playersPerTick = 0.0;
  uint32_t underruns5s = 0;
};

struct HealthState;  // shared_ptr-owned state; defined in health_snapshot.cpp

// Lock-free Soloist vitals published by the link/PCM/WebSocket producers and
// read by the snapshot thread (and tests). Timestamps are milliseconds on a
// monotonic clock; 0 means "not seen yet". All fields default to 0.
// lastFlushToPcmMs is not a timestamp: it is the measured duration in ms from
// a flush request to the first PCM frame that followed it (0 = not measured).
struct SoloistVitals {
  std::atomic<uint64_t> lastPcmMs{0};
  std::atomic<uint64_t> lastActiveAudioMs{0};
  std::atomic<uint64_t> lastWsRxMs{0};
  std::atomic<uint64_t> wsPollLagMaxMs{0};
  std::atomic<uint32_t> wsReconnects{0};
  std::atomic<uint32_t> wsStallsTotal{0};
  std::atomic<uint32_t> connectFails{0};
  std::atomic<uint32_t> backoffMs{0};
  std::atomic<uint32_t> pcmQDepth{0};
  std::atomic<uint32_t> pcmQMax{0};
  std::atomic<uint64_t> pcmDropsTotal{0};
  std::atomic<uint64_t> cmdSent{0};
  std::atomic<uint64_t> cmdFail{0};
  std::atomic<uint64_t> lastCmdMs{0};
  std::atomic<uint64_t> flushEpoch{0};
  std::atomic<uint64_t> lastFlushToPcmMs{0};
  std::atomic<uint32_t> lastHangSeq{0};

  void reset() {
    lastPcmMs.store(0, std::memory_order_relaxed);
    lastActiveAudioMs.store(0, std::memory_order_relaxed);
    lastWsRxMs.store(0, std::memory_order_relaxed);
    wsPollLagMaxMs.store(0, std::memory_order_relaxed);
    wsReconnects.store(0, std::memory_order_relaxed);
    wsStallsTotal.store(0, std::memory_order_relaxed);
    connectFails.store(0, std::memory_order_relaxed);
    backoffMs.store(0, std::memory_order_relaxed);
    pcmQDepth.store(0, std::memory_order_relaxed);
    pcmQMax.store(0, std::memory_order_relaxed);
    pcmDropsTotal.store(0, std::memory_order_relaxed);
    cmdSent.store(0, std::memory_order_relaxed);
    cmdFail.store(0, std::memory_order_relaxed);
    lastCmdMs.store(0, std::memory_order_relaxed);
    flushEpoch.store(0, std::memory_order_relaxed);
    lastFlushToPcmMs.store(0, std::memory_order_relaxed);
    lastHangSeq.store(0, std::memory_order_relaxed);
  }
};

// Process-wide Soloist vitals (lock-free; safe to update from any thread).
SoloistVitals& soloistVitals();

// Formats one concise "soloist-vitals ..." line (with a trailing newline).
// Ages are nowMs - timestamp, or -1 when the timestamp is 0 (unseen).
// flush_to_pcm_ms is the last flush-to-PCM duration directly (not an age).
// Pass rssKb or openFds as -1 when unavailable.
std::string formatSoloistVitalsLine(uint64_t nowMs, int64_t rssKb, int openFds);

class HealthSnapshotWriter {
 public:
  HealthSnapshotWriter();
  ~HealthSnapshotWriter();
  HealthSnapshotWriter(const HealthSnapshotWriter&) = delete;
  HealthSnapshotWriter& operator=(const HealthSnapshotWriter&) = delete;

  // Lifecycle: start() and stop() MUST bracket the sink lifecycle, i.e. no sink
  // producer thread may call noteSink() while start()/stop() is replacing or
  // releasing state_. stop() clears the raw active_ pointer before state_ can be
  // released; start() calls stop() first and publishes a fresh state only after
  // it is ready, so a previous worker never races a new one. Never replace
  // state_ while a sink producer is active: noteSink() does not take a mutex.
  // Starts the snapshot thread (restarting a previous one first). `logWarn`
  // replaces the Warn-level log on a failed write (tests). Returns false only
  // if the thread could not be spawned.
  bool start(std::string path, std::chrono::milliseconds interval = std::chrono::seconds(60),
             bool includeTracks = false,
             std::function<void(const std::string&)> logWarn = nullptr);
  // Signals the worker, clears active_ (no new notes accepted) and returns
  // without joining: the worker observes the stop flag on its next wait tick and
  // exits on its own. Callers must stop the sink producer before calling stop()
  // (or guarantee no noteSink() is in flight) so no seqlock write can race the
  // state_ release.
  void stop();

  // Producers: noteSink is a single-writer lock-free seqlock (no mutex, no I/O;
  // safe from the 0.3 s audio sink thread); the other notes use one mutex lock.
  void noteSink(const SinkNote& s);
  void noteSoloist(const char* state, unsigned stalls);
  void noteInput(const char* input);
  void noteOnline(const char* source, bool paused);
  void noteWarn(Component c);
  void noteTrack(std::string_view title, std::string_view artist);

 private:
  std::shared_ptr<HealthState> state_;
  std::atomic<HealthState*> active_{nullptr};  // state_.get(); producers lock state_->mu directly
  std::thread thread_;
};

// The payload's own writer (one per process), safe to call before start().
HealthSnapshotWriter& healthSnapshot();
bool startHealthSnapshotWriter(const std::string& path,
                               std::chrono::milliseconds interval = std::chrono::seconds(60),
                               bool includeTracks = false,
                               std::function<void(const std::string&)> logWarn = nullptr);
void stopHealthSnapshotWriter();

}  // namespace sr
