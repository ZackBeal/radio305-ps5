// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 ZackBeal
#pragma once
// source=net: Spotify's audio over TCP. On the console it comes from Soloist through slx's
// built-in fake libpulse (slx-ps5: port/slx/fakepulse); for tests it can come from a PC bridge
// (scripts/soloist-bridge.py).
//
// Protocol on TCP :9204, one client at a time (the sender reconnects after a drop):
//   bridge -> payload: frames [u8 type][u32 little-endian length][payload]
//     1 PCM    s16le stereo 48 kHz, any length (whole frames)
//     2 META   UTF-8 "title\nartist\nalbum\ntrackId"
//     3 COVER  JPEG/PNG bytes (the payload decodes it; the console needs no internet)
//     4 FLUSH  empty: drop buffered audio (track change, seek)
//     5 STATE  1 byte: 1 playing, 0 paused
//     6 SIGNAL 4 bytes: u16 LE pre-gain peak, u16 LE gain permille (0 = phone muted)
//   payload -> bridge: text lines "next", "prev", "pause", "resume"
//
// The capture is live, so there is no backpressure: when the pipeline is full
// (pause menu, or the PC clock running slightly fast) incoming audio is dropped.
#include <atomic>
#include <cstdint>
#include <functional>
#include <mutex>
#include <string>
#include <utility>
#include <vector>

#include "../audio/pcm_pipeline.hpp"
#include "../sink/sinks.hpp"
#include "controllable.hpp"

namespace sr {

// What SoloistLink watches to spot a Soloist that keeps its WebSocket alive (playing frames every
// 10 s) while its audio pipeline has stopped: the arrival time of the last PCM frame, and whether
// any PCM ever arrived (the first arrival is what ends the startup window). NetSource implements
// it; tests use a fake with a settable timestamp.
class PcmArrivalProbe {
 public:
  // Fix D: event-site timing hook. SoloistLink installs it (the logger lives there); the probe
  // invokes it from accept() success ("bridge-accept") and from the first valid PCM after an
  // accept ("pcm-first"), with the steady-clock event timestamp. Event-driven, so an event that
  // precedes the WebSocket handshake is still reported at its own time.
  using TimingHook = std::function<void(const char* event, uint64_t atMs)>;

  virtual ~PcmArrivalProbe() = default;
  virtual uint64_t lastPcmArrivalMs() const = 0;
  // Steady-clock ms of the last accepted bridge connection (0 = none yet). A fresh accept is
  // evidence of life for the restart grace: a restarted slx reconnects its audio before it sends
  // any PCM, and the old process's PCM clock is stale. Kept separate from lastPcmArrivalMs(),
  // which must keep meaning "valid PCM received" (hasEverReceivedPcm depends on it).
  virtual uint64_t lastBridgeAcceptMs() const = 0;
  virtual bool hasEverReceivedPcm() const = 0;
  // Issue #1 peak/audio-active secondary signal: steady-clock ms of the last valid PCM frame whose peak
  // sample exceeded NetSource::kSilenceThreshold (0 = none yet). A Soloist that wedges writing
  // valid but zero-filled frames keeps lastPcmArrivalMs() fresh, so arrival alone cannot see it.
  virtual uint64_t lastNonSilencePcmMs() const = 0;
  // Phone-volume protection (Opus M2): steady-clock ms of the last frame that proved the audio
  // source is active: a post-gain peak above the silence threshold, or an AUDIO_SIGNAL report
  // with a pre-gain peak above it or a zero phone-volume gain (phone muted by the user, not a
  // Soloist hang). Defaults to lastNonSilencePcmMs() so existing test probes need no change.
  virtual uint64_t lastActiveAudioMs() const { return lastNonSilencePcmMs(); }
  virtual void setTimingHook(TimingHook fn) const = 0;
};

class NetSource final : public Controllable, public PcmArrivalProbe {
 public:
  static constexpr uint32_t kRate = 48000;
  static constexpr uint32_t kMaxFrame = 8u << 20;  // covers are < 8 MB
  // |s16| peak above this counts as audible audio (~-60 dBFS). Below it a frame is treated as
  // silence for the hang detector's peak/audio-active signal.
  static constexpr int kSilenceThreshold = 32;
  // AUDIO_SIGNAL (type 6) freshness window (Astra m4): a silent PCM frame only refreshes
  // lastActiveAudioMs_ from audioSignalActive_ while the last active report is at most this old.
  static constexpr uint64_t kAudioSignalFreshMs = 3000;

  NetSource(uint16_t port, std::vector<MetadataSink*> meta, std::string bindAddress = "127.0.0.1")
      : port_(port), bindAddress_(std::move(bindAddress)), meta_(std::move(meta)) {}
  // Blocks until `running` goes false.
  void run(PcmPipeline& pipe, const std::atomic<bool>& running);

  void next() override { send("next\n"); }
  void previous() override { send("prev\n"); }
  void setPaused(bool p) override { send(p ? "pause\n" : "resume\n"); }

  // Frames the pipeline dropped for the current connection (reset on every accept).
  uint64_t droppedFrames() const { return dropped_; }
  // PcmArrivalProbe (hang detection): the steady-clock time of the last valid PCM frame (0 = none
  // yet), and whether any ever arrived. FLUSH, META and zero-byte/malformed PCM never move it.
  uint64_t lastPcmArrivalMs() const override { return lastPcmArrivalMs_.load(std::memory_order_acquire); }
  uint64_t lastBridgeAcceptMs() const override { return lastBridgeAcceptMs_.load(std::memory_order_acquire); }
  bool hasEverReceivedPcm() const override { return lastPcmArrivalMs_.load(std::memory_order_acquire) != 0; }
  uint64_t lastNonSilencePcmMs() const override {
    return lastNonSilencePcmMs_.load(std::memory_order_acquire);
  }
  uint64_t lastActiveAudioMs() const override {
    return lastActiveAudioMs_.load(std::memory_order_acquire);
  }
  // True once a frame above kSilenceThreshold arrived on the CURRENT bridge connection (reset on
  // accept): the arrival clock cannot tell zero-filled frames from real audio.
  bool hasReceivedNonSilencePcm() const { return nonSilenceSeen_.load(std::memory_order_acquire); }
  void setTimingHook(TimingHook fn) const override;
  // While a music folder is tuned, Spotify's audio is dropped (it is paused anyway).
  std::atomic<bool> muted{false};

 private:
  // Returns true if superseded by a pending connection on ls, false on EOF/error/stop.
  bool serve(int ls, int fd, PcmPipeline& pipe, const std::atomic<bool>& running);
  void handle(uint8_t type, std::vector<uint8_t>& body, PcmPipeline& pipe);
  void send(const char* line);
  // Copies the hook under timingMx_ and calls it outside the lock (never blocks the accept/PCM
  // path on a logger). Const: the probe interface hands out const pointers.
  void fireTiming(const char* event, uint64_t atMs) const;

  uint16_t port_;
  std::string bindAddress_;
  std::vector<MetadataSink*> meta_;
  std::mutex fdMx_;
  int clientFd_ = -1;  // guarded by fdMx_
  std::atomic<uint64_t> dropped_{0};  // frames dropped by the CURRENT bridge connection (reset on accept)
  std::atomic<uint64_t> lastPcmArrivalMs_{0};  // steady-clock ms of the last valid PCM frame
  std::atomic<uint64_t> lastBridgeAcceptMs_{0};  // steady-clock ms of the last accept() success
  // peak/audio-active secondary signal (Issue #1): a Soloist wedge writes valid zero-filled PCM, which
  // keeps lastPcmArrivalMs_ fresh. This clock only advances on frames with a peak above
  // kSilenceThreshold, and nonSilenceSeen_ is the per-connection "audible audio arrived" flag.
  std::atomic<uint64_t> lastNonSilencePcmMs_{0};  // steady-clock ms of the last audible PCM frame
  std::atomic<bool> nonSilenceSeen_{false};       // audible PCM on the CURRENT connection (reset on accept)
  // Phone-volume protection (Opus M2): audible/active audio including AUDIO_SIGNAL pre-gain
  // peak or gain==0; the signal flag says the current connection's phone attenuation explains
  // silent post-gain PCM (per connection, reset on accept). lastAudioSignalMs_ is the freshness
  // stamp of the active report (Astra m4): silent PCM only counts as active while it is fresh.
  std::atomic<uint64_t> lastActiveAudioMs_{0};
  std::atomic<uint64_t> lastAudioSignalMs_{0};
  bool audioSignalActive_ = false;
  bool pcmTimedSinceAccept_ = false;  // "pcm-first" timing fired for the current connection
  mutable std::mutex timingMx_;       // guards timingHook_
  mutable TimingHook timingHook_;
  std::vector<uint8_t> carry_;   // a partial PCM frame split across messages
  std::vector<uint8_t> joined_;  // carry_ + the next message (reused: no allocation per message)
  uint64_t flushEpoch_ = 0;      // per-source FLUSH count (vitals + per-flush debug)
  uint64_t flushAtMs_ = 0;       // steady-clock ms of the pending FLUSH
  bool flushPending_ = false;
  uint64_t pcmQMax_ = 0;         // max buffered frames seen this source lifetime
  uint64_t pcmDropsTotal_ = 0;   // lifetime dropped frames (pcmDropsTotal vital)
};

}  // namespace sr
