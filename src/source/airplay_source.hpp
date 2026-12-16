// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 ZackBeal
#pragma once
// Production AirPlay 1 (RAOP) source: an RTSP server on TCP (one client at a
// time; a newer client supersedes a stale one), per-connection UDP audio,
// control and timing sockets, and an optional mDNS _raop._tcp advertisement.
// Audio goes through a jitter buffer, is decrypted (AES-128-CBC), decoded
// (ALAC or L16) at fixed unity digital volume (the sender's volume slider is
// ignored, like Spotify; level matching is the mixer's airplay_boost_db),
// resampled to 48 kHz and pushed into the PcmPipeline only while
// setActive(true) and not paused. Otherwise decoded audio is dropped, so
// live UDP never stalls.
#include <netinet/in.h>

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "../airplay/dacp.hpp"
#include "../audio/pcm_pipeline.hpp"
#include "controllable.hpp"

namespace sr {

namespace mdns {
class MdnsResponder;
}

struct AirPlayConfig {
  uint16_t rtspPort = 9206;               // 0 = ephemeral port (tests)
  std::string friendlyName = "Radio 305";
  std::string bindAddress;                // optional IPv4 override (empty = auto-detect)
  bool advertiseMdns = true;
  uint16_t mdnsPort = 5353;               // 0 = ephemeral (tests)
  std::array<uint8_t, 6> mac{};           // all zero = derive a stable MAC from friendlyName
  size_t jitterTargetPackets = 24;
  // Tests only: the DACP port to use instead of the one resolved over mDNS (0 = resolve).
  uint16_t dacpPortOverride = 0;
};

struct AirPlayStatus {
  bool connected = false;
  bool playing = false;
  bool paused = false;                    // local (GTA) pause, see setPaused()
  bool canSkip = false;                   // connected and the sender's DACP service is ready
  std::string title;
  std::string artist;
  std::string album;
};

class AirPlaySource final : public Controllable {
 public:
  static constexpr uint32_t kRate = 48000;
  using StatusFn = std::function<void(const AirPlayStatus&)>;
  using CoverFn = std::function<void(const std::vector<uint8_t>&)>;  // 128x128 RGBA, empty = clear

  AirPlaySource(AirPlayConfig cfg, PcmPipeline& pipe, StatusFn onStatus, CoverFn onCover = {});
  ~AirPlaySource() override;

  AirPlaySource(const AirPlaySource&) = delete;
  AirPlaySource& operator=(const AirPlaySource&) = delete;

  // Starts the RTSP listener (and mDNS when advertiseMdns). Returns false if
  // the RTSP port cannot be bound. A second call while running is a no-op.
  bool start();
  // Stops mDNS, closes any live client, joins every thread. Idempotent.
  void stop();

  // Attaches callbacks and atomically replays the cached status and cover to
  // them, serialized against live callbacks via cbMu_.
  void setCallbacks(StatusFn onStatus, CoverFn onCover);

  // Gating from StationSwitch: PCM is pushed only while active.
  void setActive(bool active);
  bool isActive() const { return active_.load(); }

  // Local GTA pause (Controllable): holds the PCM push, reflected in status().paused, and
  // sends "pause" / "play" to the sender over DACP.
  void setPaused(bool paused) override;
  // Controllable: the wheel's skip, sent to the sender over DACP ("nextitem" / "previtem").
  void next() override;
  void previous() override;

  uint16_t boundPort() const { return static_cast<uint16_t>(boundPort_.load()); }
  // Advertised IPv4 (auto-detected in start(), or bindAddress when given).
  std::string localIp() const;

  AirPlayStatus status() const;
  // Last decoded cover art (128x128 RGBA, empty if none).
  std::vector<uint8_t> cover() const;

 private:
  struct Conn;  // one RTSP connection: UDP sockets, jitter, decoder (airplay_source.cpp)

  struct Pending {
    int fd = -1;
    uint32_t peerNet = 0;  // RTSP peer IPv4, network byte order
  };

  void rtspLoop();
  static Pending acceptClient(int listenFd);
  // Serves one client until it closes, is superseded (returned), or stop().
  Pending serveConnection(Pending pending);
  bool openUdp(Conn& c);
  void udpLoop(Conn& c);
  void onControlPacket(Conn& c, const uint8_t* data, size_t len);
  void onTimingPacket(Conn& c, const uint8_t* data, size_t len, const sockaddr_in& from);
  void ingestRtp(Conn& c, const uint8_t* data, size_t len);
  void sendResend(const Conn& c, uint16_t firstSeq, uint16_t count);
  void popReady(Conn& c);
  bool decodeFrame(Conn& c, const std::vector<uint8_t>& data, std::vector<int16_t>& pcm);
  void emit(Conn& c, std::vector<int16_t>& pcm);

  // Status and cover. Mutations happen under mu_; notifications run after it
  // is released, under cbMu_ only, with duplicate/out-of-order suppression.
  // canSkip is derived after every mutation (connected && dacpReady_).
  void updateStatus(const std::function<void(AirPlayStatus&)>& mutate);
  void notifyStatus(const AirPlayStatus& st, uint64_t seq);
  void setCover(std::vector<uint8_t> rgba);  // empty clears; no-op if already empty
  void notifyCover(const std::vector<uint8_t>& rgba, uint64_t seq);
  void resetConnection();                    // status cleared, cover cleared

  AirPlayConfig cfg_;
  PcmPipeline& pipe_;
  std::array<uint8_t, 6> mac_{};            // resolved in start()

  std::mutex cbMu_;                         // guards onStatus_/onCover_ and serializes their calls
  StatusFn onStatus_;
  CoverFn onCover_;
  uint64_t deliveredStatusSeq_ = 0;         // guarded by cbMu_
  uint64_t deliveredCoverSeq_ = 0;          // guarded by cbMu_

  mutable std::mutex mu_;                   // guards status_, cover_, statusSeq_, coverSeq_
  AirPlayStatus status_;
  std::vector<uint8_t> cover_;
  uint64_t statusSeq_ = 0;
  uint64_t coverSeq_ = 0;
  bool dacpReady_ = false;                  // guarded by mu_: the sender's DACP service resolved

  mutable std::mutex ipMu_;                 // guards localIp_
  std::string localIp_;

  std::atomic<bool> active_{false};
  std::atomic<bool> paused_{false};
  std::atomic<bool> running_{false};
  std::atomic<bool> stopping_{false};
  std::atomic<int> boundPort_{0};
  std::atomic<int> listenFd_{-1};

  std::mutex stopMu_;                       // serializes start()/stop(); guards rtspThread_, mdns_
  std::thread rtspThread_;
  std::unique_ptr<sr::mdns::MdnsResponder> mdns_;
  // DACP remote control. Callbacks fire on the RTSP, DACP worker and mDNS threads, never
  // with a lock of this class held; stop() joins all three before it returns.
  sr::airplay::DacpClient dacp_;
};

}  // namespace sr
