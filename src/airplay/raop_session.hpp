// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 ZackBeal
#pragma once
// AirPlay 1 (RAOP) RTSP session state machine: pure text in, text out. The
// caller owns the sockets and the UDP ports. It parses each request with
// rtsp::parseRequest, passes it to handleRequest, writes the returned bytes,
// and reacts to the callbacks (open ports, feed the decoder, show metadata).
// No sockets and no threads.
//
// Lifecycle: Init -ANNOUNCE-> Announced -SETUP-> Setup -RECORD-> Recording
// -TEARDOWN-> Closed. A request the current state does not allow gets 455.
// OPTIONS is allowed in every state. PAUSE and GET_PARAMETER are
// acknowledged (no state change, no callback) once announced, but not in Init.
#include <array>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "airplay/dmap.hpp"
#include "airplay/raop_key.hpp"
#include "airplay/rtsp.hpp"
#include "airplay/sdp.hpp"

namespace sr::airplay {

enum class SessionState { Init, Announced, Setup, Recording, Closed };

struct SessionConfig {
  std::array<uint8_t, 4> localIpv4{};
  std::array<uint8_t, 6> mac{};
  uint16_t serverPort = 0;   // our audio port, echoed in the SETUP Transport
  uint16_t controlPort = 0;  // our control port, echoed in the SETUP Transport
  uint16_t timingPort = 0;   // our timing port, echoed in the SETUP Transport
  uint32_t audioLatency = 11025;
  const char* privateKeyPem = kRaopPrivateKeyPem;
};

// Every callback is optional (an empty std::function is skipped).
struct SessionCallbacks {
  // key and iv are zero-filled when the SDP is not encrypted.
  std::function<void(const SdpInfo&, const uint8_t key[16], const uint8_t iv[16], bool encrypted)> onAnnounce;
  std::function<void(uint16_t clientControlPort, uint16_t clientTimingPort)> onSetup;
  // hasSeq is false when RTP-Info is absent or its seq is unparseable.
  std::function<void(bool hasSeq, uint16_t seq, uint32_t rtptime)> onRecord;
  std::function<void(bool hasSeq, uint16_t nextSeq, uint32_t rtptime)> onFlush;
  std::function<void(const TrackMeta&)> onMetadata;
  // data is nullptr and len is 0 for image/none or an empty body.
  std::function<void(std::string_view mime, const uint8_t* data, size_t len)> onCover;
  std::function<void(float volumeDb)> onVolume;
  std::function<void()> onTeardown;
  // Fires when a valid DACP-ID / Active-Remote pair is first complete or
  // either value changes. Both values are already validated and trimmed.
  std::function<void(const std::string& dacpId, const std::string& activeRemote)> onDacp;
};

class RaopSession {
 public:
  RaopSession(SessionConfig config, SessionCallbacks callbacks);

  // Returns the full RTSP response bytes for one parsed request. Every
  // request gets a response; bad input yields a 4xx, never an exception.
  std::string handleRequest(const rtsp::Request& req);

  SessionState state() const { return state_; }
  bool closed() const { return state_ == SessionState::Closed; }
  // The last ANNOUNCE that was accepted (default-constructed before that).
  const SdpInfo& sdp() const { return sdp_; }

 private:
  using Headers = std::vector<std::pair<std::string, std::string>>;

  struct Reply {
    int status = 200;
    const char* reason = "OK";
    Headers headers;
    std::string body;
    bool closeConnection = false;
  };

  static Reply reply(int status, const char* reason);
  Reply handleOptions();
  Reply handleAnnounce(const rtsp::Request& req);
  Reply handleSetup(const rtsp::Request& req);
  Reply handleRecord(const rtsp::Request& req);
  Reply handleFlush(const rtsp::Request& req);
  Reply handleSetParameter(const rtsp::Request& req);
  Reply handleTeardown();

  SessionConfig cfg_;
  SessionCallbacks cb_;
  SessionState state_ = SessionState::Init;
  SdpInfo sdp_;
  std::string dacpId_;
  std::string activeRemote_;
  std::string reportedDacpId_;
  std::string reportedActiveRemote_;
};

}  // namespace sr::airplay
