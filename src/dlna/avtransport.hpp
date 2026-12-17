// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 ZackBeal
#pragma once
// AVTransport state machine for the DLNA PoC: pure logic over parsed SOAP
// requests, no sockets and no threads. Consumes sr::dlna::soap::Request and
// produces response / fault envelopes via sr::dlna::soap::buildResponse and
// buildFault.
#include <cstdint>
#include <mutex>
#include <string>
#include <string_view>

#include "soap.hpp"

namespace sr::dlna::avtransport {

enum class TransportState { Stopped, Playing, Paused, NoMediaPresent };

// Observer for the "something happened" bits a caller cares about.
// All methods have a default empty impl (abstract base, virtual methods).
// Called synchronously from handle(), but always with the Transport lock
// released: a listener may call back into Transport (e.g. setState()) without
// deadlocking. Must not block for long; the caller's HTTP loop waits for it.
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

// Thread-safe: every public method (handle, state, currentUri,
// currentMetadata, setState, setRelTimeSeconds) takes an internal mutex, so
// the HTTP accept loop (handle) and a playback/EOF thread (setState,
// setRelTimeSeconds) may call in concurrently. Listener callbacks are invoked
// from handle() after the lock is released (see Listener above).
class Transport {
 public:
  explicit Transport(Config cfg, Listener* listener = nullptr);

  // Current state (for diagnostics / tests).
  TransportState state() const;
  std::string currentUri() const;
  std::string currentMetadata() const;

  // Player-driven state/progress updates (e.g. when a track reaches EOF so
  // controllers auto-advance). They only set the field; Play/Pause/Stop
  // transition guards still live in handle().
  void setState(TransportState s);
  void setRelTimeSeconds(uint32_t sec);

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
  // Guards state_, currentUri_, currentMetadata_, relTimeSec_. Never held
  // while listener_ is called: handle() drops it before firing the callback.
  mutable std::mutex mu_;
  TransportState state_ = TransportState::Stopped;
  std::string currentUri_;
  std::string currentMetadata_;
  uint32_t relTimeSec_ = 0;
};

}  // namespace sr::dlna::avtransport
