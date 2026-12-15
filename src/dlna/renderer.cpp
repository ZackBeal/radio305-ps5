// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 ZackBeal
#include "renderer.hpp"

#include <functional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace sr::dlna {
namespace {

// SOAP dispatch result: the envelope to send and whether it is a fault
// (mirrors avtransport::Transport::HandleResult).
struct SoapResult {
  std::string envelope;
  bool fault = false;
};

using SoapDispatcher = std::function<SoapResult(const soap::Request&)>;

constexpr const char* kConnectionManagerService =
    "urn:schemas-upnp-org:service:ConnectionManager:1";
constexpr const char* kRenderingControlService =
    "urn:schemas-upnp-org:service:RenderingControl:1";

// Methods compare case-insensitively: normalise to uppercase (ASCII).
std::string upperMethod(std::string_view method) {
  std::string out(method);
  for (char& c : out) {
    if (c >= 'a' && c <= 'z') c = static_cast<char>(c - 'a' + 'A');
  }
  return out;
}

// Common UPnP SOAP HTTP framing: 200 on success, 500 on a SOAP fault.
std::string soapHttpResponse(const SoapResult& result) {
  return http::buildResponse(
      result.fault ? 500 : 200, result.fault ? "Internal Server Error" : "OK",
      {{"Content-Type", "text/xml; charset=\"utf-8\""},
       {"EXT", ""},
       {"SERVER", "Linux/5.0 UPnP/1.0 Radio305/0.1"}},
      result.envelope);
}

std::string badRequest() { return http::buildResponse(400, "Bad Request", {}, ""); }

// Shared SOAP-action handling for the three control endpoints: validate the
// SOAPAction header and the envelope, then let `dispatch` (which sees the
// envelope's own ActionId) produce the SOAP response.
std::string handleSoap(const http::Request& req, const SoapDispatcher& dispatch) {
  const std::string soapAction = req.header("SOAPAction");
  if (soapAction.empty()) return badRequest();
  if (!soap::parseSoapAction(soapAction)) return badRequest();

  const auto parsed = soap::parseEnvelope(req.body);
  if (!parsed) {
    return soapHttpResponse({soap::buildFault(501, "Action Failed"), true});
  }
  return soapHttpResponse(dispatch(*parsed));
}

SoapResult invalidAction() { return {soap::buildFault(401, "Invalid Action"), true}; }

// ConnectionManager stub: the fixed answers a basic control point needs.
SoapResult handleConnectionManager(const soap::Request& req) {
  if (req.id.serviceType != kConnectionManagerService) return invalidAction();
  const std::string& action = req.id.action;
  if (action == "GetProtocolInfo") {
    return {soap::buildResponse(req.id,
                                 {{"Source", ""},
                                  {"Sink", "http-get:*:audio/wav:*,http-get:*:audio/L16:*,"
                                           "http-get:*:audio/x-wav:*"}}),
            false};
  }
  if (action == "GetCurrentConnectionIDs") {
    return {soap::buildResponse(req.id, {{"ConnectionIDs", "0"}}), false};
  }
  if (action == "GetCurrentConnectionInfo") {
    return {soap::buildResponse(req.id,
                                 {{"RcsID", "-1"},
                                  {"AVTransportID", "-1"},
                                  {"ProtocolInfo", ""},
                                  {"PeerConnectionManager", ""},
                                  {"PeerConnectionID", "-1"},
                                  {"Direction", "Input"},
                                  {"Status", "OK"}}),
            false};
  }
  return invalidAction();
}

// RenderingControl stub: fixed volume/mute, setters accepted and ignored.
SoapResult handleRenderingControl(const soap::Request& req) {
  if (req.id.serviceType != kRenderingControlService) return invalidAction();
  const std::string& action = req.id.action;
  if (action == "GetVolume") {
    return {soap::buildResponse(req.id, {{"CurrentVolume", "100"}}), false};
  }
  if (action == "GetMute") {
    return {soap::buildResponse(req.id, {{"CurrentMute", "0"}}), false};
  }
  if (action == "SetVolume" || action == "SetMute") {
    return {soap::buildResponse(req.id, {}), false};
  }
  return invalidAction();
}

}  // namespace

Renderer::Renderer(RendererConfig cfg, avtransport::Listener* listener)
    : cfg_(std::move(cfg)), transport_(avtransport::Config{}, listener) {}

const avtransport::Transport& Renderer::transport() const { return transport_; }

avtransport::Transport& Renderer::transport() { return transport_; }

std::string Renderer::handle(const http::Request& req) {
  // Paths are case-sensitive; methods are not.
  const std::string method = upperMethod(req.method);
  const std::string& path = req.target;

  if (path == "/desc.xml") {
    if (method != "GET") return http::methodNotAllowed();
    return http::ok("text/xml", descriptors::deviceDescription(cfg_.device));
  }
  if (path == "/AVTransport/scpd.xml") {
    if (method != "GET") return http::methodNotAllowed();
    return http::ok("text/xml", descriptors::avTransportScpd());
  }
  if (path == "/ConnectionManager/scpd.xml") {
    if (method != "GET") return http::methodNotAllowed();
    return http::ok("text/xml", descriptors::connectionManagerScpd());
  }
  if (path == "/RenderingControl/scpd.xml") {
    if (method != "GET") return http::methodNotAllowed();
    return http::ok("text/xml", descriptors::renderingControlScpd());
  }
  if (path == "/AVTransport/control") {
    if (method != "POST") return http::methodNotAllowed();
    return handleSoap(req, [this](const soap::Request& soapReq) {
      const auto result = transport_.handle(soapReq);
      return SoapResult{result.envelope, result.fault};
    });
  }
  if (path == "/ConnectionManager/control") {
    if (method != "POST") return http::methodNotAllowed();
    return handleSoap(req, [](const soap::Request& soapReq) {
      return handleConnectionManager(soapReq);
    });
  }
  if (path == "/RenderingControl/control") {
    if (method != "POST") return http::methodNotAllowed();
    return handleSoap(req, [](const soap::Request& soapReq) {
      return handleRenderingControl(soapReq);
    });
  }
  return http::notFound();
}

}  // namespace sr::dlna
