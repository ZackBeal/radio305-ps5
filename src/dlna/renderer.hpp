// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 ZackBeal
#pragma once
// DLNA renderer "hub": a pure-logic HTTP route dispatcher that ties the
// device/SCPD descriptors, the SOAP layer and the AVTransport state machine
// into HTTP responses. No sockets, no threads.
#include <string>

#include "avtransport.hpp"
#include "descriptors.hpp"
#include "http.hpp"

namespace sr::dlna {

struct RendererConfig {
  descriptors::DeviceInfo device;  // uuid, friendlyName, etc.
};

class Renderer {
 public:
  // Takes a listener to receive AVTransport events (SetUri, Play, Stop, Pause).
  // Listener lifetime must outlive the Renderer.
  Renderer(RendererConfig cfg, avtransport::Listener* listener = nullptr);

  // Dispatch one HTTP request. Returns the full HTTP response text to send
  // back on the connection. Always returns a valid HTTP/1.1 response (never
  // throws); unhandled paths map to 404, wrong methods to 405.
  std::string handle(const http::Request& req);

  // Diagnostics for tests.
  const avtransport::Transport& transport() const;
  avtransport::Transport& transport();

 private:
  RendererConfig cfg_;
  avtransport::Transport transport_;
};

}  // namespace sr::dlna
