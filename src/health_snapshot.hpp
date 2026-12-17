// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 ZackBeal
#pragma once
// On-console diagnostic snapshot (L5-10): /data/radio305/health.txt, one small
// bounded file a maintainer can ask for in a GitHub issue instead of four MiB
// of logs. Producers only store scalars under a mutex (no I/O, safe from the
// 0.3 s audio sink thread); a dedicated thread formats the whole schema and
// publishes it atomically every 60 s. Redaction is on by default: with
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

class HealthSnapshotWriter {
 public:
  HealthSnapshotWriter();
  ~HealthSnapshotWriter();
  HealthSnapshotWriter(const HealthSnapshotWriter&) = delete;
  HealthSnapshotWriter& operator=(const HealthSnapshotWriter&) = delete;

  // Starts the snapshot thread (restarting a previous one first). `logWarn`
  // replaces the Warn-level log on a failed write (tests). Returns false only
  // if the thread could not be spawned.
  bool start(std::string path, std::chrono::milliseconds interval = std::chrono::seconds(60),
             bool includeTracks = false,
             std::function<void(const std::string&)> logWarn = nullptr);
  // Signals the worker and returns without joining: the worker observes the
  // stop flag on its next wait tick and exits on its own.
  void stop();

  // Producers: one mutex lock + scalar assignments, never any I/O.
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
