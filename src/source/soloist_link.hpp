// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 ZackBeal
#pragma once
// SoloistLink: talks to Spotify Soloist's local WebSocket API (soloist --ws ADDR:PORT)
// when Soloist runs on the same console (port/slx):
//   - follows playback_state / track_changed -> wheel label (title, artist) + cover art
//   - turns the wheel's controls into Soloist commands (skip_next, skip_prev, pause, play)
// Covers come from i.scdn.co over HTTPS when a CA bundle is readable (else plain HTTP); names
// are resolved with a tiny DNS client against `dns` (the payload sandbox has no resolver).
// Hang handling (L5-2): a silent socket is reconnected; repeated stalls after Soloist has answered
// once publish /data/soloist/hang for sr-launch. Silent-but-alive (Issue #1): Soloist can keep its
// WebSocket alive (playing frames every 10 s) while its audio pipeline has stopped, so SoloistLink
// also watches PCM arrival (PcmArrivalProbe) and publishes the same hang file after a long silence.
// Per-process epochs (Astra B1): arrival and silence detection reset whenever slx.id names a new
// process, so a restart loop cannot inherit the previous process's clocks.
// Identity (L5-15): /data/soloist/slx.id, written by sr-launch.
#include <atomic>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <vector>

#include "../sink/sinks.hpp"
#include "controllable.hpp"

namespace sr {

class PcmArrivalProbe;  // net_source.hpp: NetSource, or a fake in tests

// Why a bounded WebSocket read stopped (L5-2). Only WsStallTimeout counts towards hang escalation.
enum class ReadOutcome { Ok, StoppedByRequest, WsStallTimeout, PeerClosed, IoError };

// State the cover downloads share with SoloistLink. A detached worker holds a shared_ptr to it, so
// the worker can outlive the link: the destructor clears `alive` under `mu`, and from then on no
// download touches the sinks. It sits at namespace scope so a free worker function can name it.
struct SoloistCovers {
  std::mutex mu;
  bool alive = true;
  uint32_t gen = 0;     // newest request; older downloads are dropped
  std::vector<MetadataSink*> meta;
  std::string dns, ca;  // resolver and CA bundle, copied in: a worker needs no `this`
  // L5-12: one download at a time. `inflight` is set while a worker runs; `pending` holds the newest
  // request that arrived meanwhile (an older pending one is replaced: drop-oldest).
  bool inflight = false;
  struct Pending {
    std::string url;
    uint32_t gen;
  };
  std::optional<Pending> pending;
  // Test seams (tests/soloist_link_test.cpp). Production leaves `fetch` empty and `failSpawn` false.
  std::function<std::vector<uint8_t>(const std::string& url)> fetch;
  bool failSpawn = false;  // the next spawn throws, as a failed std::thread construction does
};

class SoloistLinkTest;  // tests/soloist_link_test.cpp: drives the private helpers directly

class SoloistLink final : public Controllable {
  friend class SoloistLinkTest;

 public:
  static constexpr size_t kMaxMessage = 4u << 20;  // one WebSocket message (Soloist's states are ~10 KB)
  static constexpr double kOfflineAfterS = 45;     // unreachable this long: Offline (before: Connecting)
  static constexpr int kBaseBackoffMs = 2000;      // first reconnect delay
  static constexpr int kMaxBackoffMs = 30000;      // backoff cap
  static constexpr uint64_t kHealthyConnectedMs = 15000;  // sustained healthy connection resets backoff
  static constexpr unsigned kMaxHangPublishesPerSession = 3;
  static constexpr uint64_t kHangRepublishCooldownMs = 75000;

  SoloistLink(std::string wsHostPort, std::string dnsServer, std::string caBundle, std::vector<MetadataSink*> meta);
  ~SoloistLink() override;

  void next() override { command("skip_next"); }
  void previous() override { command("skip_prev"); }
  void setPaused(bool p) override { command(p ? "pause" : "play"); }

  // Issue #1 hang detection wiring (called by the owner after construction; safe live): the audio
  // side to watch, and whether Spotify is the active, unmuted input (NetSource::muted). Without
  // either, silent-but-alive detection stays off (the WS-stall escalation still works).
  void setAudioWatch(const PcmArrivalProbe* probe, const std::atomic<bool>* spotifyMuted);

 private:
  // The Soloist process as sr-launch published it in slx.id (one key=value per line).
  struct SlxId {
    int pid = 0;
    std::string comm;
    long long start_sec = 0;
    long long start_usec = 0;
    bool valid = false;
  };
  static constexpr const char* kSlxIdPath = "/data/soloist/slx.id";
  static constexpr const char* kHangPath = "/data/soloist/hang";
  static constexpr unsigned kEscalateStalls = 3;  // stalls in a row (once Soloist has answered) before a hang file

  void run();
  void handle(const std::string& text);
  // Issue #1: status=playing + no PCM for a long silence -> hang file for sr-launch (publish-once
  // per slx process). Called once per WebSocket frame from run(), AFTER the frame was applied;
  // cheap when idle.
  void maybeDetectHang();
  // Issue #1: the per-frame tail run() calls after applying a frame: samples spotifyMuted for the
  // true->false (unmute) edge, evaluates maybeDetectHang() on the fresh state, clears a published
  // Stalled once PCM flows again while status is playing, and re-reads slx.id on a ~10 s cadence
  // (a restarted Soloist that never dropped the WebSocket still re-arms the hang detector).
  void afterFrameWatch();
  // Samples spotifyMuted; a true->false transition stamps lastUnmuteMs_ (run() thread).
  void noteMuteEdge();
  void command(const char* name);
  // Drops every queued cover request and bumps the generation, so a download still running for an
  // earlier request is discarded when it finishes. Leaves covers_->inflight alone (the worker owns it).
  void cancelPendingCovers();
  void fetchCover(std::string url);
  void setLink(SourceLink l);  // to the sinks, on change
  void waitStop(int ms);       // cancelable sleep: returns early once running_ is cleared
  // Fix D: one structured line "[ms since core start]" per lifecycle event (ws-connect,
  // slx-pid, status-playing, pcm-first, bridge-accept). They size kStartupGraceMs. `atMs` is the
  // event's own timestamp when known (0 = now). bridge-accept/pcm-first arrive through the
  // PcmArrivalProbe hook installed in setAudioWatch, so they are stamped at the event site.
  void timingLog(const char* event, uint64_t atMs = 0);
  // Reads slx.id; a missing, oversized or malformed file leaves slxId_ invalid (never throws).
  void readSlxId(const char* path = kSlxIdPath);
  // Writes the hang file for sr-launch, including hang_id=<pid>-<seq> and reason=<reason>.
  // False when slx.id is invalid or the write fails. Marks the session only on success.
  bool publishHangFile(const char* path = kHangPath, const char* reason = "ws-stall");
  // Best-effort unlink of a recovered hang file only when it still carries our hang_id.
  bool unlinkPublishedHangIfMatches(const char* path);
  void clearHangPublishedState();
  // A new WebSocket connection is up. The hang flag is lifetime-scoped (per slx process): a
  // reconnect does not clear it, only a new slx pid in slx.id does (readSlxId).
  void startConnection();
  // A connection ended with `outcome`. Returns true when the caller must publish the hang file now.
  bool recordDisconnect(ReadOutcome outcome);
  // Pure escalation decision: enough stalls in a row, Soloist has answered at least once in this
  // process's lifetime, and no hang file yet this session.
  static bool shouldEscalate(unsigned stalls, bool hadAnyFrameEver, bool alreadyPublishedThisSession);
  // Reconnect delay in +/-20% around backoffMs_ (deterministic per-instance LCG).
  int nextBackoffDelayMs();
  void noteHealthy();
  // Per-frame/per-tick metrics: poll lag, sustained-connected backoff reset, periodic ring vitals.
  void onReadTick(uint64_t pollLagMs);
  // Astra M3 + Opus Major #2: a monotonic gap over 15 s (Rest Mode / suspend) re-baselines the
  // graces instead of treating the pre-suspend clocks as stale silence.
  void noteMonotonicTick(uint64_t now);
  void updateVitals();
  void buildVitalsSummary(char* out, size_t cap) const;

  std::string host_;
  uint16_t port_ = 9090;
  std::vector<MetadataSink*> meta_;
  std::thread thread_;
  std::atomic<bool> running_{true};
  // Kept alive for the timing hook: a probe worker may still hold the hook after this link dies.
  std::shared_ptr<std::atomic<bool>> alive_ = std::make_shared<std::atomic<bool>>(true);
  std::mutex stopMu_;
  std::condition_variable stopCv_;  // wakes the reconnect/backoff waits on stop
  std::atomic<int> backoffMs_{kBaseBackoffMs};  // capped exponential reconnect delay
  uint32_t backoffLcg_ = 0x9E3779B9u;           // per-instance deterministic jitter source
  std::mutex wsMx_;
  int fd_ = -1;  // guarded by wsMx_ for writes
  std::string lastKey_, lastStatus_, lastCover_;
  SourceLink link_ = SourceLink::Ready;  // run() thread; starts at Connecting
  SlxId slxId_;                          // run() thread only
  // Last valid slx.id identity seen (run() thread): a change means sr-launch restarted Soloist, so
  // the per-process epoch and hang state are re-armed (kept across an absent/invalid read).
  bool slxSeen_ = false;
  int seenSlxPid_ = 0;
  long long seenSlxSec_ = 0, seenSlxUsec_ = 0;
  // SolistLink process-local epoch (Astra B1): reset whenever slx.id changes / first valid id.
  // NetSource's lifetime clocks are never reset by us: comparisons against epochStartMs_ decide
  // what happened in THIS slx process.
  uint64_t epochStartMs_ = 0;          // when this slx identity was first seen
  uint64_t epochFirstConnectMs_ = 0;   // first WS connect for this identity (set once, never on flaps)
  bool wsUp_ = false;                  // a WebSocket connection is currently established
  // Per-connection auth (valid status / auth_state on THIS socket): cleared by startConnection().
  bool connAuthReady_ = false;             // authenticated auth_state or valid status/now-playing seen
  // Soloist's is_active flag: false when this device is not the active Connect target. Written only
  // by handle() (run() thread); read by command() and maybeDetectHang(). Defaults to true, so frames
  // without is_active (legacy Soloist, tests) keep the link active. Reset to true per connection.
  std::atomic<bool> deviceActive_{true};
  // Once per link lifetime: the schema key names of the first auth_state and first playback frame
  // are logged (allowlisted names only, never values). Never reset, so reconnect flaps stay quiet.
  bool loggedAuthKeys_ = false;
  bool loggedStateKeys_ = false;
  // Process-scoped auth (Astra B1): set by an authenticated auth_state or valid status/now-playing;
  // cleared only on a new slx.id or an explicit SignedOut. Silent reconnects keep it, so an
  // authenticated process that later stalls silently still escalates.
  bool epochAuthReady_ = false;
  bool lastAuthReady_ = false;         // snapshot taken before clearing state on disconnect
  bool lastWasPlaying_ = false;        // snapshot taken before lastStatus_ is cleared on disconnect
  std::atomic<unsigned> consecutiveStalls_{0};  // WS stalls in a row; any complete frame resets it
  std::atomic<bool> hadAnyFrameEver_{false};    // reset only on slx.id change
  bool hangPublishedThisSession_ = false;       // only set when publishHangFile() succeeds
  // Which trigger published the hang: true = the silence (peak/audio-active) signal. The recovery
  // path uses it so the zero-filled frames that caused a silence trip cannot immediately clear Stalled.
  bool hangWasSilence_ = false;
  // True while the hang file on disk is our silent-playing report (publishHangFile succeeded with
  // that reason). Only such a file is unlinked when the device goes inactive or Soloist signs out;
  // a ws-stall report is left for sr-launch.
  bool hangPublishedSilentPlaying_ = false;
  uint64_t lastHangPublishMs_ = 0;              // last successful publish (cooldown anchor)
  uint64_t lastHangAttemptMs_ = 0;              // last publish attempt (failed retry cooldown, M7)
  unsigned hangPublishCountThisSession_ = 0;    // successful publishes for this slx process
  uint64_t hangSeq_ = 0;                        // process-lifetime hang_id sequence
  std::string lastPublishedHangId_;             // "pid-seq" used in the hang file we wrote
  std::atomic<uint64_t> cmdSeq_{0};             // command sequence for debug/vitals correlation
  uint64_t lastWsRxMs_ = 0;                     // last complete WebSocket frame (steady-clock ms)
  uint64_t lastRingVitalsMs_ = 0;               // last sr::recordRingVitals emission
  bool wsEverConnected_ = false;                // wsReconnects counts every upgrade after the first
  uint64_t lastPcmSeenMs_ = 0;                  // healthy-connection PCM edge detector
  // Issue #1 silent-but-alive detection (run() thread only, except the atomics set by setAudioWatch).
  std::atomic<const PcmArrivalProbe*> pcmProbe_{nullptr};
  std::atomic<const std::atomic<bool>*> spotifyMuted_{nullptr};
  uint64_t connectedAtMs_ = 0;         // WebSocket came up (steady-clock ms)
  uint64_t lastTrackChangeMs_ = 0;     // track_changed / a new item's key (steady-clock ms)
  uint64_t lastPlayingTransitionMs_ = 0;  // status non-playing -> playing (resume grace)
  // Last inactive -> active transition, or a reconnect while inactive (steady-clock ms). Lower bound for
  // the PCM and silence clocks in maybeDetectHang, so a reactivated device gets a full threshold window.
  // 0 = never (an active reconnect leaves it alone).
  uint64_t lastDeviceActiveMs_ = 0;
  uint64_t lastMonotonicTickMs_ = 0;   // last observe of the monotonic clock (Rest Mode jump detect)
  uint64_t restResumeMs_ = 0;          // monotonic jump re-baseline point (silence/arrival anchor)
  uint64_t lastUnmuteMs_ = 0;          // Spotify input muted true -> false (input-return grace)
  bool wasMuted_ = true;               // previous sampled spotifyMuted (run() thread)
  uint64_t lastHangLogMs_ = 0;         // rate limit for the trip log
  uint64_t lastDiagLogMs_ = 0;         // rate limit for the "no PCM yet" diagnostic line
  uint64_t lastSilenceDiagLogMs_ = 0;  // rate limit for the "silent PCM" diagnostic line
  uint64_t lastSlxIdCheckMs_ = 0;      // last periodic slx.id re-read (afterFrameWatch, ~10 s)
  // A new slx pid/start time in slx.id (a restart). Kept for the older timing diagnostics.
  uint64_t lastSlxChangeMs_ = 0;
  // Fix D timing instrumentation: [ms since core start] for the event-site timing lines
  // (bridge-accept and pcm-first come through the PcmArrivalProbe hook installed by setAudioWatch).
  uint64_t coreStartMs_ = 0;
  std::string slxIdPath_ = kSlxIdPath;  // target of the last readSlxId; the periodic re-read uses it
  std::string hangPath_ = kHangPath;  // publishHangFile target (test seam)
  std::function<uint64_t()> nowMs_;   // monotonic ms; empty = steady_clock (test seam)
  uint64_t nowMs() const;
  static uint64_t steadyNowMs();
  // Cover downloads run detached (a dead network can hold one for ~30 s, which must not hold up a
  // stop) and deliver through this shared state (SoloistCovers above). At most one runs at a time.
  std::shared_ptr<SoloistCovers> covers_ = std::make_shared<SoloistCovers>();
};

}  // namespace sr
