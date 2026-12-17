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

// Route on the path component only (RFC 7230 5.3.2): drop a query string and
// an absolute-form scheme+authority prefix ("http://host/a?b" -> "/a").
std::string pathOf(std::string_view target) {
  const size_t query = target.find('?');
  if (query != std::string_view::npos) target = target.substr(0, query);
  constexpr std::string_view kHttps = "https://";
  constexpr std::string_view kHttp = "http://";
  std::string_view scheme;
  if (target.substr(0, kHttps.size()) == kHttps) {
    scheme = kHttps;
  } else if (target.substr(0, kHttp.size()) == kHttp) {
    scheme = kHttp;
  }
  if (!scheme.empty()) {
    const size_t pathStart = target.find('/', scheme.size());
    target = pathStart == std::string_view::npos ? std::string_view("/") : target.substr(pathStart);
  }
  return std::string(target);
}

// HEAD (RFC 7230 4.3.2): the response is computed exactly as for GET, but the
// message body is omitted; the headers (incl. Content-Length) stay as GET's.
std::string omitBodyForHead(const std::string& response) {
  const size_t headerEnd = response.find("\r\n\r\n");
  return headerEnd == std::string::npos ? response : response.substr(0, headerEnd + 4);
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
                                  {"Sink", descriptors::kSinkProtocolInfo
                                           }}),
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
  // HEAD is served like GET, minus the body (control points often probe with it).
  const bool head = method == "HEAD";
  const std::string routeMethod = head ? "GET" : method;
  const std::string path = pathOf(req.target);

  if (path == "/desc.xml") {
    if (routeMethod != "GET") return http::methodNotAllowed();
    const std::string response = http::ok("text/xml", descriptors::deviceDescription(cfg_.device));
    return head ? omitBodyForHead(response) : response;
  }
  if (path == "/AVTransport/scpd.xml") {
    if (routeMethod != "GET") return http::methodNotAllowed();
    const std::string response = http::ok("text/xml", descriptors::avTransportScpd());
    return head ? omitBodyForHead(response) : response;
  }
  if (path == "/ConnectionManager/scpd.xml") {
    if (routeMethod != "GET") return http::methodNotAllowed();
    const std::string response = http::ok("text/xml", descriptors::connectionManagerScpd());
    return head ? omitBodyForHead(response) : response;
  }
  if (path == "/RenderingControl/scpd.xml") {
    if (routeMethod != "GET") return http::methodNotAllowed();
    const std::string response = http::ok("text/xml", descriptors::renderingControlScpd());
    return head ? omitBodyForHead(response) : response;
  }
  if (path == "/AVTransport/control") {
    if (method != "POST") {
      const std::string response = http::methodNotAllowed();
      return head ? omitBodyForHead(response) : response;
    }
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
  const std::string response = http::notFound();
  return head ? omitBodyForHead(response) : response;
}

}  // namespace sr::dlna
