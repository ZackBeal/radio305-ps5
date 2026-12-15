// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 ZackBeal
#pragma once
// AVTransport state machine for the DLNA PoC: pure logic over parsed SOAP
// requests, no sockets and no threads. Consumes sr::dlna::soap::Request and
// produces response / fault envelopes via sr::dlna::soap::buildResponse and
// buildFault.
#include <cstdint>
#include <string>
#include <string_view>

#include "soap.hpp"

namespace sr::dlna::avtransport {

enum class TransportState { Stopped, Playing, Paused };

// Observer for the "something happened" bits a caller cares about.
// All methods have a default empty impl (abstract base, virtual methods).
// Called synchronously from handle(). Must be safe to call under a lock.
struct Listener {
  virtual ~Listener() = default;
  virtual void onSetUri(std::string_view uri, std::string_view metadata) {
    (void)uri;
    (void)metadata;
  }
  virtual void onPlay() {}
  virtual void onPause() {}
  virtual void onStop() {}
};

struct Config {
  std::string serviceType = "urn:schemas-upnp-org:service:AVTransport:1";
};

// Not thread-safe; the PoC caller serializes handle() calls.
class Transport {
 public:
  explicit Transport(Config cfg, Listener* listener = nullptr);

  // Current state (for diagnostics / tests).
  TransportState state() const;
  std::string currentUri() const;
  std::string currentMetadata() const;

  // Player-driven state/progress updates (called on the same serialized thread
  // as handle(), e.g. when a track reaches EOF so controllers auto-advance).
  void setState(TransportState s) { state_ = s; }
  void setRelTimeSeconds(uint32_t sec) { relTimeSec_ = sec; }

  // Handle a parsed SOAP request. Returns the full SOAP response envelope
  // (success) or fault envelope (on an unknown/invalid action). The caller
  // sets the HTTP status to 200 on success, 500 on fault.
  struct HandleResult {
    std::string envelope;
    bool fault = false;
  };
  HandleResult handle(const sr::dlna::soap::Request& req);

 private:
  Config cfg_;
  Listener* listener_;
  TransportState state_ = TransportState::Stopped;
  std::string currentUri_;
  std::string currentMetadata_;
  uint32_t relTimeSec_ = 0;
  // thread safety: assume single-threaded for the PoC. The PoC caller
  // serializes handle() calls (see the note above Transport).
};

}  // namespace sr::dlna::avtransport
