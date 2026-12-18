// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 ZackBeal
#include "health_snapshot.hpp"

#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <string>
#include <utility>

#include "platform/atomic_file.hpp"
#include "platform/log.hpp"
#include "platform/redact.hpp"

#ifndef SR_VERSION
#define SR_VERSION "unknown"
#endif

namespace sr {

namespace {

enum class SoloistState : uint8_t { Connecting, Offline, SignedOut, Ready };
enum class InputSource : uint8_t { Spotify, Local, Dlna, AirPlay };
enum class CoverSource : uint8_t { None, Deezer, MusicBrainz };

const char* soloistStateName(SoloistState s) {
  switch (s) {
    case SoloistState::Connecting: return "connecting";
    case SoloistState::Offline: return "offline";
    case SoloistState::SignedOut: return "signed-out";
    case SoloistState::Ready: return "ready";
  }
  return "connecting";
}

SoloistState soloistStateFrom(const char* s) {
  const std::string_view v = s ? s : "";
  if (v == "ready") return SoloistState::Ready;
  if (v == "offline") return SoloistState::Offline;
  if (v == "signed-out" || v == "signed out" || v == "signedout") return SoloistState::SignedOut;
  return SoloistState::Connecting;
}

const char* inputSourceName(InputSource s) {
  switch (s) {
    case InputSource::Spotify: return "spotify";
    case InputSource::Local: return "local";
    case InputSource::Dlna: return "dlna";
    case InputSource::AirPlay: return "airplay";
  }
  return "local";
}

InputSource inputSourceFrom(const char* s) {
  const std::string_view v = s ? s : "";
  if (v == "spotify") return InputSource::Spotify;
  if (v == "dlna") return InputSource::Dlna;
  if (v == "airplay") return InputSource::AirPlay;
  return InputSource::Local;
}

const char* coverSourceName(CoverSource s) {
  switch (s) {
    case CoverSource::Deezer: return "deezer";
    case CoverSource::MusicBrainz: return "mb";
    case CoverSource::None: return "none";
  }
  return "none";
}

CoverSource coverSourceFrom(const char* s) {
  const std::string_view v = s ? s : "";
  if (v == "deezer") return CoverSource::Deezer;
  if (v == "musicbrainz" || v == "mb") return CoverSource::MusicBrainz;
  return CoverSource::None;
}

}  // namespace

const char* componentName(Component c) {
  switch (c) {
    case Component::Soloist: return "soloist";
    case Component::Http: return "http";
    case Component::Dlna: return "dlna";
    case Component::AirPlay: return "airplay";
    case Component::Mixer: return "mixer";
    case Component::Covers: return "covers";
    case Component::Config: return "config";
    case Component::Fs: return "fs";
  }
  return "unknown";
}

const char* mixerHealthName(MixerHealth m) {
  switch (m) {
    case MixerHealth::Installed: return "installed";
    case MixerHealth::Standby: return "standby";
    case MixerHealth::Off: return "off";
  }
  return "off";
}

struct HealthState {
  std::mutex mu;
  std::condition_variable cv;
  bool alive = true;
  bool stop = false;
  std::chrono::steady_clock::time_point startedAt = std::chrono::steady_clock::now();

  SinkNote sink;
  SoloistState soloist = SoloistState::Connecting;
  unsigned stalls = 0;
  InputSource input = InputSource::Spotify;
  CoverSource covers = CoverSource::None;
  bool onlinePaused = false;
  bool hasWarn = false;
  Component lastWarn = Component::Config;
  std::chrono::steady_clock::time_point lastWarnAt{};
  bool trackPresent = false;
  std::string trackTitle, trackArtist;
};

namespace {

struct Snapshot {
  std::chrono::steady_clock::time_point startedAt;
  SinkNote sink;
  SoloistState soloist = SoloistState::Connecting;
  unsigned stalls = 0;
  InputSource input = InputSource::Spotify;
  CoverSource covers = CoverSource::None;
  bool onlinePaused = false;
  bool hasWarn = false;
  Component lastWarn = Component::Config;
  std::chrono::steady_clock::time_point lastWarnAt{};
  bool trackPresent = false;
  std::string trackTitle, trackArtist;
};

Snapshot copySnapshotLocked(HealthState& st, bool includeTracks) {
  Snapshot s;
  s.startedAt = st.startedAt;
  s.sink = st.sink;
  s.soloist = st.soloist;
  s.stalls = st.stalls;
  s.input = st.input;
  s.covers = st.covers;
  s.onlinePaused = st.onlinePaused;
  s.hasWarn = st.hasWarn;
  s.lastWarn = st.lastWarn;
  s.lastWarnAt = st.lastWarnAt;
  s.trackPresent = st.trackPresent;
  if (includeTracks) {
    s.trackTitle = st.trackTitle;
    s.trackArtist = st.trackArtist;
  }
  return s;
}

// The whole schema is formatted here, on the snapshot thread only: fixed
// field order, one line each, bounded well under 1 KiB.
std::string formatSnapshot(const Snapshot& s, bool includeTracks,
                           std::chrono::steady_clock::time_point now) {
  char line[256];
  std::string out;
  out.reserve(384);

  long long upMin = std::chrono::duration_cast<std::chrono::minutes>(now - s.startedAt).count();
  if (upMin < 0) upMin = 0;
  std::snprintf(line, sizeof line, "radio305 %s up %02lldh%02lldm\n", SR_VERSION, upMin / 60, upMin % 60);
  out += line;

  std::snprintf(line, sizeof line, "sink=native station=%08x/%d mixer=%s\n", s.sink.stationHash, s.sink.soundId,
                mixerHealthName(s.sink.mixer));
  out += line;

  std::snprintf(line, sizeof line, "block=0x%llx ticks_5s=%u players_per_tick=%.2f underruns_5s=%u\n",
                static_cast<unsigned long long>(s.sink.block), s.sink.ticks5s, s.sink.playersPerTick,
                s.sink.underruns5s);
  out += line;

  std::snprintf(line, sizeof line, "soloist=%s stalls=%u\n", soloistStateName(s.soloist), s.stalls);
  out += line;

  std::snprintf(line, sizeof line, "input=%s covers=%s online=%s\n", inputSourceName(s.input),
                coverSourceName(s.covers), s.onlinePaused ? "paused" : "ok");
  out += line;

  if (s.hasWarn) {
    long long at = std::chrono::duration_cast<std::chrono::seconds>(s.lastWarnAt - s.startedAt).count();
    if (at < 0) at = 0;
    std::snprintf(line, sizeof line, "last-warn=%s at=%lld\n", componentName(s.lastWarn), at);
    out += line;
  }

  if (includeTracks) {
    if (s.trackPresent) {
      out += "track=" + redactTitle(s.trackTitle, 40) + " by " + redactTitle(s.trackArtist, 40) + "\n";
    } else {
      out += "track=no\n";
    }
  } else {
    out += s.trackPresent ? "track=yes\n" : "track=no\n";
  }
  return out;
}

// Free-function worker: it holds its own shared_ptr to the state, so it may
// outlive the writer (stop() never joins). It writes immediately, then every
// `interval` while the wait predicate is false.
void healthWorker(std::shared_ptr<HealthState> st, std::string path, std::chrono::milliseconds interval,
                  bool includeTracks, std::function<void(const std::string&)> logWarn) {
  std::chrono::steady_clock::time_point lastWarnLog{};
  for (;;) {
    Snapshot snap;
    {
      std::lock_guard<std::mutex> l(st->mu);
      if (st->stop || !st->alive) break;
      snap = copySnapshotLocked(*st, includeTracks);
    }
    const std::string buf = formatSnapshot(snap, includeTracks, std::chrono::steady_clock::now());
    std::string err;
    if (!atomic_file::write(path, buf, &err)) {
      const auto now = std::chrono::steady_clock::now();
      const bool never = lastWarnLog == std::chrono::steady_clock::time_point{};
      if (never || now - lastWarnLog >= std::chrono::seconds(60)) {
        lastWarnLog = now;
        if (logWarn) {
          logWarn("health: cannot write " + path + ": " + err);
        } else {
          SR_LOGT(LogLevel::Warn, 60000, "health: cannot write %s: %s", path.c_str(), err.c_str());
        }
      }
    }
    std::unique_lock<std::mutex> l(st->mu);
    if (st->cv.wait_for(l, interval, [&] { return st->stop || !st->alive; })) break;
  }
}

}  // namespace

HealthSnapshotWriter::HealthSnapshotWriter() : state_(std::make_shared<HealthState>()) {
  active_.store(state_.get(), std::memory_order_release);
}

HealthSnapshotWriter::~HealthSnapshotWriter() { stop(); }

bool HealthSnapshotWriter::start(std::string path, std::chrono::milliseconds interval, bool includeTracks,
                                 std::function<void(const std::string&)> logWarn) {
  stop();  // signal a previous worker; never joins
  if (thread_.joinable()) thread_.detach();
  if (interval <= std::chrono::milliseconds::zero()) interval = std::chrono::milliseconds(1);
  auto st = std::make_shared<HealthState>();
  st->startedAt = std::chrono::steady_clock::now();
  if (state_) {  // keep notes recorded before start (channel/song/warn from startup)
    std::lock_guard<std::mutex> l(state_->mu);
    st->sink = state_->sink;
    st->soloist = state_->soloist;
    st->stalls = state_->stalls;
    st->input = state_->input;
    st->covers = state_->covers;
    st->onlinePaused = state_->onlinePaused;
    st->hasWarn = state_->hasWarn;
    st->lastWarn = state_->lastWarn;
    st->lastWarnAt = state_->lastWarnAt;
    st->trackPresent = state_->trackPresent;
    st->trackTitle = state_->trackTitle;
    st->trackArtist = state_->trackArtist;
  }
  // Swap `active_` only after the worker thread is spawned: if std::thread throws (out of
  // threads), the previous state_ keeps serving noteXxx() callers instead of a dead pointer.
  try {
    thread_ = std::thread([st, path = std::move(path), interval, includeTracks, logWarn = std::move(logWarn)]() mutable {
      healthWorker(std::move(st), std::move(path), interval, includeTracks, std::move(logWarn));
    });
  } catch (...) {
    // st is dropped; keep the previous state_/active_. No worker runs, but notes still land.
    return false;
  }
  state_ = st;
  active_.store(st.get(), std::memory_order_release);
  return true;
}

void HealthSnapshotWriter::stop() {
  if (!state_) return;
  {
    std::lock_guard<std::mutex> l(state_->mu);
    state_->stop = true;
    state_->alive = false;
  }
  state_->cv.notify_all();
  if (thread_.joinable()) thread_.detach();
}

void HealthSnapshotWriter::noteSink(const SinkNote& s) {
  HealthState* st = active_.load(std::memory_order_acquire);
  if (!st) return;
  std::lock_guard<std::mutex> l(st->mu);
  if (!st->alive) return;
  st->sink = s;
}

void HealthSnapshotWriter::noteSoloist(const char* state, unsigned stalls) {
  HealthState* st = active_.load(std::memory_order_acquire);
  if (!st) return;
  const SoloistState ss = soloistStateFrom(state);
  std::lock_guard<std::mutex> l(st->mu);
  if (!st->alive) return;
  st->soloist = ss;
  st->stalls = stalls;
}

void HealthSnapshotWriter::noteInput(const char* input) {
  HealthState* st = active_.load(std::memory_order_acquire);
  if (!st) return;
  const InputSource src = inputSourceFrom(input);
  std::lock_guard<std::mutex> l(st->mu);
  if (!st->alive) return;
  st->input = src;
}

void HealthSnapshotWriter::noteOnline(const char* source, bool paused) {
  HealthState* st = active_.load(std::memory_order_acquire);
  if (!st) return;
  const CoverSource src = coverSourceFrom(source);
  std::lock_guard<std::mutex> l(st->mu);
  if (!st->alive) return;
  st->covers = src;
  st->onlinePaused = paused;
}

void HealthSnapshotWriter::noteWarn(Component c) {
  HealthState* st = active_.load(std::memory_order_acquire);
  if (!st) return;
  const auto now = std::chrono::steady_clock::now();
  std::lock_guard<std::mutex> l(st->mu);
  if (!st->alive) return;
  st->hasWarn = true;
  st->lastWarn = c;
  st->lastWarnAt = now;
}

void HealthSnapshotWriter::noteTrack(std::string_view title, std::string_view artist) {
  HealthState* st = active_.load(std::memory_order_acquire);
  if (!st) return;
  std::lock_guard<std::mutex> l(st->mu);
  if (!st->alive) return;
  st->trackPresent = !title.empty();
  st->trackTitle.assign(title.data(), title.size());
  st->trackArtist.assign(artist.data(), artist.size());
}

HealthSnapshotWriter& healthSnapshot() {
  static HealthSnapshotWriter writer;
  return writer;
}

bool startHealthSnapshotWriter(const std::string& path, std::chrono::milliseconds interval, bool includeTracks,
                               std::function<void(const std::string&)> logWarn) {
  return healthSnapshot().start(path, interval, includeTracks, std::move(logWarn));
}

void stopHealthSnapshotWriter() { healthSnapshot().stop(); }

}  // namespace sr
