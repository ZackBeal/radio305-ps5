// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 ZackBeal
#include "health_snapshot.hpp"

#include <dirent.h>
#include <sys/resource.h>

#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstring>
#include <string>
#include <utility>

#include "platform/atomic_file.hpp"
#include "platform/log.hpp"
#include "platform/redact.hpp"

#ifndef SR_VERSION
#define SR_VERSION "unknown"
#endif

namespace sr {

static_assert(std::atomic<uint64_t>::is_always_lock_free, "sink seqlock needs lock-free 64-bit atomics");
static_assert(std::atomic<uint32_t>::is_always_lock_free, "sink payload needs lock-free 32-bit atomics");
static_assert(std::atomic<int32_t>::is_always_lock_free, "sink payload needs lock-free 32-bit atomics");
static_assert(std::atomic<uint8_t>::is_always_lock_free, "sink payload needs lock-free 8-bit atomics");
static_assert(sizeof(float) == sizeof(uint32_t), "playersPerTick bit-cast needs a 32-bit float");

namespace {

enum class SoloistState : uint8_t { Connecting, Offline, SignedOut, Ready, Stalled };
enum class InputSource : uint8_t { Spotify, Local, Dlna, AirPlay };
enum class CoverSource : uint8_t { None, Deezer, MusicBrainz };

const char* soloistStateName(SoloistState s) {
  switch (s) {
    case SoloistState::Connecting: return "connecting";
    case SoloistState::Offline: return "offline";
    case SoloistState::SignedOut: return "signed-out";
    case SoloistState::Ready: return "ready";
    case SoloistState::Stalled: return "stalled";
  }
  return "connecting";
}

SoloistState soloistStateFrom(const char* s) {
  const std::string_view v = s ? s : "";
  if (v == "ready") return SoloistState::Ready;
  if (v == "offline") return SoloistState::Offline;
  if (v == "signed-out" || v == "signed out" || v == "signedout") return SoloistState::SignedOut;
  if (v == "stalled" || v == "stall") return SoloistState::Stalled;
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

SoloistVitals& soloistVitals() {
  static SoloistVitals v;
  return v;
}

namespace {

long long ageOrUnknown(uint64_t nowMs, uint64_t ts) {
  if (ts == 0) return -1;
  if (nowMs <= ts) return 0;
  return static_cast<long long>(nowMs - ts);
}

}  // namespace

std::string formatSoloistVitalsLine(uint64_t nowMs, int64_t rssKb, int openFds) {
  SoloistVitals& v = soloistVitals();
  char line[640];
  std::snprintf(
      line, sizeof line,
      "soloist-vitals pcm_age_ms=%lld audio_age_ms=%lld ws_age_ms=%lld "
      "ws_poll_lag_max_ms=%llu ws_reconnects=%u ws_stalls_total=%u connect_fails=%u "
      "backoff_ms=%u pcm_q_depth=%u pcm_q_max=%u pcm_drops_total=%llu "
      "cmd_sent=%llu cmd_fail=%llu cmd_age_ms=%lld flush_epoch=%llu flush_to_pcm_ms=%llu "
      "last_hang_seq=%u rss_kb=%lld open_fds=%d\n",
      ageOrUnknown(nowMs, v.lastPcmMs.load(std::memory_order_relaxed)),
      ageOrUnknown(nowMs, v.lastActiveAudioMs.load(std::memory_order_relaxed)),
      ageOrUnknown(nowMs, v.lastWsRxMs.load(std::memory_order_relaxed)),
      static_cast<unsigned long long>(v.wsPollLagMaxMs.load(std::memory_order_relaxed)),
      v.wsReconnects.load(std::memory_order_relaxed), v.wsStallsTotal.load(std::memory_order_relaxed),
      v.connectFails.load(std::memory_order_relaxed), v.backoffMs.load(std::memory_order_relaxed),
      v.pcmQDepth.load(std::memory_order_relaxed), v.pcmQMax.load(std::memory_order_relaxed),
      static_cast<unsigned long long>(v.pcmDropsTotal.load(std::memory_order_relaxed)),
      static_cast<unsigned long long>(v.cmdSent.load(std::memory_order_relaxed)),
      static_cast<unsigned long long>(v.cmdFail.load(std::memory_order_relaxed)),
      ageOrUnknown(nowMs, v.lastCmdMs.load(std::memory_order_relaxed)),
      static_cast<unsigned long long>(v.flushEpoch.load(std::memory_order_relaxed)),
      static_cast<unsigned long long>(v.lastFlushToPcmMs.load(std::memory_order_relaxed)),
      v.lastHangSeq.load(std::memory_order_relaxed), static_cast<long long>(rssKb), openFds);
  return line;
}

struct HealthState {
  std::mutex mu;
  std::condition_variable cv;
  bool alive = true;
  bool stop = false;
  std::chrono::steady_clock::time_point startedAt = std::chrono::steady_clock::now();

  // SinkNote: single-writer lock-free seqlock (noteSink is the only writer;
  // healthWorker reads it with a retry loop). sinkSeq is even when quiescent.
  std::atomic<uint64_t> sinkSeq{0};
  std::atomic<uint32_t> sinkStationHash{0};
  std::atomic<int32_t> sinkSoundId{-1};
  std::atomic<uint8_t> sinkMixer{static_cast<uint8_t>(MixerHealth::Off)};
  std::atomic<uint64_t> sinkBlock{0};
  std::atomic<uint32_t> sinkTicks5s{0};
  std::atomic<uint32_t> sinkPlayersBits{0};  // float bits of playersPerTick
  std::atomic<uint32_t> sinkUnderruns5s{0};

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

// Seqlock writer (single writer: noteSink; start() also seeds a fresh state
// before publishing it). seq+1 (odd) announces the write, seq+2 (even) ends it.
void storeSinkNote(HealthState& st, const SinkNote& n) {
  const uint64_t seq = st.sinkSeq.load(std::memory_order_relaxed);
  st.sinkSeq.store(seq + 1u, std::memory_order_relaxed);
  // Release fence publishes the odd sequence before any relaxed payload store.
  std::atomic_thread_fence(std::memory_order_release);
  st.sinkStationHash.store(n.stationHash, std::memory_order_relaxed);
  st.sinkSoundId.store(int32_t(n.soundId), std::memory_order_relaxed);
  st.sinkMixer.store(static_cast<uint8_t>(n.mixer), std::memory_order_relaxed);
  st.sinkBlock.store(n.block, std::memory_order_relaxed);
  st.sinkTicks5s.store(n.ticks5s, std::memory_order_relaxed);
  const float players = static_cast<float>(n.playersPerTick);
  uint32_t bits = 0;
  std::memcpy(&bits, &players, sizeof bits);
  st.sinkPlayersBits.store(bits, std::memory_order_relaxed);
  st.sinkUnderruns5s.store(n.underruns5s, std::memory_order_relaxed);
  st.sinkSeq.store(seq + 2u, std::memory_order_release);
}

// Seqlock reader: retries up to 64 times; when a writer never quiesces it falls
// back to the last coherent snapshot (or the default SinkNote).
SinkNote loadSinkNote(const HealthState& st, SinkNote& lastGood) {
  for (int attempt = 0; attempt < 64; ++attempt) {
    const uint64_t s1 = st.sinkSeq.load(std::memory_order_acquire);
    if (s1 & 1u) continue;
    SinkNote n;
    n.stationHash = st.sinkStationHash.load(std::memory_order_relaxed);
    n.soundId = int(st.sinkSoundId.load(std::memory_order_relaxed));
    n.mixer = static_cast<MixerHealth>(st.sinkMixer.load(std::memory_order_relaxed));
    n.block = st.sinkBlock.load(std::memory_order_relaxed);
    n.ticks5s = st.sinkTicks5s.load(std::memory_order_relaxed);
    const uint32_t bits = st.sinkPlayersBits.load(std::memory_order_relaxed);
    float players = 0.0f;
    std::memcpy(&players, &bits, sizeof players);
    n.playersPerTick = double(players);
    n.underruns5s = st.sinkUnderruns5s.load(std::memory_order_relaxed);
    std::atomic_thread_fence(std::memory_order_acquire);
    const uint64_t s2 = st.sinkSeq.load(std::memory_order_relaxed);
    if (s1 == s2) {
      lastGood = n;
      return n;
    }
  }
  return lastGood;
}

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

// Best-effort process RSS in KiB from /proc/self/status, else getrusage;
// -1 when unavailable (e.g. no procfs on console).
int64_t sampleRssKb() {
  if (FILE* f = std::fopen("/proc/self/status", "r")) {
    char buf[256];
    while (std::fgets(buf, sizeof buf, f)) {
      if (std::strncmp(buf, "VmRSS:", 6) == 0) {
        unsigned long long kb = 0;
        if (std::sscanf(buf + 6, "%llu", &kb) == 1) {
          std::fclose(f);
          return static_cast<int64_t>(kb);
        }
      }
    }
    std::fclose(f);
  }
  struct rusage ru {};
  if (::getrusage(RUSAGE_SELF, &ru) == 0 && ru.ru_maxrss > 0) {
    return static_cast<int64_t>(ru.ru_maxrss);
  }
  return -1;
}

// Best-effort open FD count from /proc/self/fd (minus the probe's own dir
// descriptor); -1 when unavailable.
int sampleOpenFds() {
  DIR* d = ::opendir("/proc/self/fd");
  if (!d) return -1;
  int count = 0;
  while (const dirent* e = ::readdir(d)) {
    if (e->d_name[0] == '.' &&
        (e->d_name[1] == '\0' || (e->d_name[1] == '.' && e->d_name[2] == '\0'))) {
      continue;
    }
    ++count;
  }
  ::closedir(d);
  return count > 0 ? count - 1 : 0;
}

// The whole schema is formatted here, on the snapshot thread only: fixed
// field order, one line each, bounded well under 1 KiB.
std::string formatSnapshot(const Snapshot& s, bool includeTracks,
                           std::chrono::steady_clock::time_point now, uint64_t nowMs,
                           int64_t rssKb, int openFds) {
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
  out += formatSoloistVitalsLine(nowMs, rssKb, openFds);
  return out;
}

// Free-function worker: it holds its own shared_ptr to the state, so it may
// outlive the writer (stop() never joins). It writes immediately, then every
// `interval` while the wait predicate is false.
void healthWorker(std::shared_ptr<HealthState> st, std::string path, std::chrono::milliseconds interval,
                  bool includeTracks, std::function<void(const std::string&)> logWarn) {
  std::chrono::steady_clock::time_point lastWarnLog{};
  SinkNote lastSink;
  for (;;) {
    Snapshot snap;
    {
      std::lock_guard<std::mutex> l(st->mu);
      if (st->stop || !st->alive) break;
      snap = copySnapshotLocked(*st, includeTracks);
    }
    snap.sink = loadSinkNote(*st, lastSink);
    const auto now = std::chrono::steady_clock::now();
    const uint64_t nowMs =
        static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::milliseconds>(now.time_since_epoch()).count());
    const std::string buf =
        formatSnapshot(snap, includeTracks, now, nowMs, sampleRssKb(), sampleOpenFds());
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
    SinkNote lastGood;
    const SinkNote carried = loadSinkNote(*state_, lastGood);
    std::lock_guard<std::mutex> l(state_->mu);
    storeSinkNote(*st, carried);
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
  // Publish the new state only after the worker thread is spawned: if std::thread throws
  // (out of threads), active_ stays clear (stop() cleared it) and producers safely no-op
  // instead of writing through a dangling pointer.
  try {
    thread_ = std::thread([st, path = std::move(path), interval, includeTracks, logWarn = std::move(logWarn)]() mutable {
      healthWorker(std::move(st), std::move(path), interval, includeTracks, std::move(logWarn));
    });
  } catch (...) {
    // st is dropped; active_ stays nullptr, so producers return without writing.
    return false;
  }
  state_ = st;
  active_.store(st.get(), std::memory_order_release);
  return true;
}

void HealthSnapshotWriter::stop() {
  if (!state_) {
    active_.store(nullptr, std::memory_order_release);
    return;
  }
  {
    std::lock_guard<std::mutex> l(state_->mu);
    state_->stop = true;
    state_->alive = false;
  }
  state_->cv.notify_all();
  // Clear the raw producer pointer before state_ can be replaced or destroyed:
  // noteSink() does not take the mutex, so a stale active_ would be a UAF.
  active_.store(nullptr, std::memory_order_release);
  if (thread_.joinable()) thread_.detach();
}

// Single-writer lock-free seqlock: no mutex and no I/O, so noteSink never
// stalls the 0.3 s audio sink thread. Callers must serialize (the sink thread
// is the only writer) and start()/stop() must bracket its lifecycle.
void HealthSnapshotWriter::noteSink(const SinkNote& s) {
  HealthState* st = active_.load(std::memory_order_acquire);
  if (!st) return;
  storeSinkNote(*st, s);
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
