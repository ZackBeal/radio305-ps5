// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 ZackBeal
// dlna::Renderer: HTTP route dispatch over descriptors, SOAP and AVTransport.
#include <cstdio>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "dlna/renderer.hpp"

static int g_fail = 0;
#define CHECK(c) \
  do { if (!(c)) { std::fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); ++g_fail; } } while (0)

static bool has(const std::string& s, const std::string& needle) {
  return s.find(needle) != std::string::npos;
}

// The message body after the header terminator ("" if there is none).
static std::string bodyOf(const std::string& response) {
  const size_t headerEnd = response.find("\r\n\r\n");
  return headerEnd == std::string::npos ? std::string() : response.substr(headerEnd + 4);
}

static const char* kAvService = "urn:schemas-upnp-org:service:AVTransport:1";
static const char* kCmService = "urn:schemas-upnp-org:service:ConnectionManager:1";
static const char* kRcService = "urn:schemas-upnp-org:service:RenderingControl:1";

using sr::dlna::http::Request;

static Request httpReq(
    const std::string& method, const std::string& target,
    std::vector<std::pair<std::string, std::string>> headers = {},
    const std::string& body = "") {
  Request req;
  req.method = method;
  req.target = target;
  req.version = "HTTP/1.1";
  req.headers = std::move(headers);
  req.body = body;
  return req;
}

static std::string soapEnvelope(const std::string& service, const std::string& action,
                                const std::string& inner = "") {
  return "<?xml version=\"1.0\" encoding=\"utf-8\"?>"
         "<s:Envelope xmlns:s=\"http://schemas.xmlsoap.org/soap/envelope/\" "
         "s:encodingStyle=\"http://schemas.xmlsoap.org/soap/encoding/\">"
         "<s:Body><u:" +
         action + " xmlns:u=\"" + service + "\">" + inner + "</u:" + action +
         "></s:Body></s:Envelope>";
}

static Request soapReq(const std::string& target, const std::string& service,
                       const std::string& action, const std::string& inner = "") {
  return httpReq("POST", target,
                 {{"SOAPAction", "\"" + service + "#" + action + "\""},
                  {"Content-Type", "text/xml; charset=\"utf-8\""}},
                 soapEnvelope(service, action, inner));
}

struct RecordingListener : sr::dlna::avtransport::Listener {
  int setUriCalls = 0;
  std::string uri;
  std::string metadata;

  void onSetUri(std::string_view u, std::string_view m) override {
    ++setUriCalls;
    uri = std::string(u);
    metadata = std::string(m);
  }
};

int main() {
  RecordingListener listener;
  sr::dlna::RendererConfig cfg;
  cfg.device.uuid = "12345678-1234-1234-1234-1234567890ab";
  cfg.device.friendlyName = "MyBox";
  sr::dlna::Renderer renderer(cfg, &listener);

  // GET /desc.xml: the device description with our friendly name.
  const std::string desc = renderer.handle(httpReq("GET", "/desc.xml"));
  CHECK(has(desc, "HTTP/1.1 200 OK\r\n"));
  CHECK(has(desc, "<friendlyName>MyBox</friendlyName>"));

  // Methods are case-insensitive.
  CHECK(has(renderer.handle(httpReq("get", "/desc.xml")), "HTTP/1.1 200 OK\r\n"));

  // HEAD is answered like GET but with no message body (RFC 7230 4.3.2); the
  // headers, including GET's Content-Length, are kept.
  const std::string headDesc = renderer.handle(httpReq("HEAD", "/desc.xml"));
  CHECK(has(headDesc, "HTTP/1.1 200 OK\r\n"));
  CHECK(has(headDesc, "Content-Type: text/xml"));
  CHECK(has(headDesc, "Content-Length: " + std::to_string(bodyOf(desc).size())));
  CHECK(bodyOf(headDesc).empty());

  // The request-target is normalized before routing: a query string and an
  // absolute-form target (RFC 7230 5.3.2) both reach /desc.xml.
  CHECK(renderer.handle(httpReq("GET", "/desc.xml?foo=bar")) == desc);
  CHECK(renderer.handle(httpReq("GET", "http://host/desc.xml")) == desc);

  // GET the SCPDs.
  const std::string avScpd = renderer.handle(httpReq("GET", "/AVTransport/scpd.xml"));
  CHECK(has(avScpd, "HTTP/1.1 200 OK\r\n"));
  CHECK(has(avScpd, "<name>SetAVTransportURI</name>"));
  CHECK(has(renderer.handle(httpReq("GET", "/ConnectionManager/scpd.xml")),
            "<name>GetProtocolInfo</name>"));
  CHECK(has(renderer.handle(httpReq("GET", "/RenderingControl/scpd.xml")),
            "<name>GetVolume</name>"));

  // Unknown path -> 404; wrong method on a listed path -> 405.
  CHECK(has(renderer.handle(httpReq("GET", "/unknown")), "HTTP/1.1 404 Not Found\r\n"));
  CHECK(has(renderer.handle(httpReq("POST", "/desc.xml")),
            "HTTP/1.1 405 Method Not Allowed\r\n"));
  CHECK(has(renderer.handle(httpReq("GET", "/AVTransport/control")),
            "HTTP/1.1 405 Method Not Allowed\r\n"));

  // SetAVTransportURI through the hub: 200, the listener is told, and the
  // transport state reflects the URI.
  const std::string uri = "http://example.com/track.wav";
  const std::string setResp = renderer.handle(soapReq(
      "/AVTransport/control", kAvService, "SetAVTransportURI",
      "<InstanceID>0</InstanceID><CurrentURI>" + uri +
          "</CurrentURI><CurrentURIMetaData>meta</CurrentURIMetaData>"));
  CHECK(has(setResp, "HTTP/1.1 200 OK\r\n"));
  CHECK(has(setResp, "SetAVTransportURIResponse"));
  CHECK(has(setResp, "Content-Type: text/xml; charset=\"utf-8\""));
  CHECK(has(setResp, "EXT:"));
  CHECK(has(setResp, "SERVER: Linux/5.0 UPnP/1.0 Radio305/0.1"));
  CHECK(renderer.transport().currentUri() == uri);
  CHECK(listener.setUriCalls == 1);
  CHECK(listener.uri == uri);
  CHECK(listener.metadata == "meta");

  // Missing SOAPAction header -> 400, and nothing is dispatched.
  const std::string noHeaderBody = soapEnvelope(kAvService, "SetAVTransportURI",
                                                "<CurrentURI>http://x/other.wav</CurrentURI>");
  const std::string missing = renderer.handle(httpReq("POST", "/AVTransport/control", {}, noHeaderBody));
  CHECK(has(missing, "HTTP/1.1 400 Bad Request\r\n"));
  CHECK(renderer.transport().currentUri() == uri);
  CHECK(listener.setUriCalls == 1);

  // Unparseable SOAPAction header -> 400 too.
  const std::string badAction = renderer.handle(httpReq(
      "POST", "/AVTransport/control", {{"SOAPAction", "garbage"}}, noHeaderBody));
  CHECK(has(badAction, "HTTP/1.1 400 Bad Request\r\n"));

  // Unparseable envelope -> 500 with fault 501.
  const std::string badBody =
      renderer.handle(httpReq("POST", "/AVTransport/control",
                              {{"SOAPAction", std::string(kAvService) + "#Play"}}, "not xml"));
  CHECK(has(badBody, "HTTP/1.1 500 Internal Server Error\r\n"));
  CHECK(has(badBody, "errorCode>501"));

  // ConnectionManager stub: protocol info advertises MP3, WAV and L16, using
  // the same shared string as the SCPD default.
  const std::string protoInfo =
      renderer.handle(soapReq("/ConnectionManager/control", kCmService, "GetProtocolInfo"));
  CHECK(has(protoInfo, "HTTP/1.1 200 OK\r\n"));
  CHECK(has(protoInfo, "audio/mpeg"));
  CHECK(has(protoInfo, "audio/wav"));
  CHECK(has(protoInfo, "audio/L16"));
  CHECK(has(protoInfo, sr::dlna::descriptors::kSinkProtocolInfo));
  CHECK(has(renderer.handle(soapReq("/ConnectionManager/control", kCmService,
                                    "GetCurrentConnectionIDs")),
            "<ConnectionIDs>0</ConnectionIDs>"));

  // RenderingControl stub: volume 100; unknown actions fault 401 over HTTP 500.
  const std::string volume =
      renderer.handle(soapReq("/RenderingControl/control", kRcService, "GetVolume"));
  CHECK(has(volume, "HTTP/1.1 200 OK\r\n"));
  CHECK(has(volume, "<CurrentVolume>100</CurrentVolume>"));
  const std::string unknown =
      renderer.handle(soapReq("/RenderingControl/control", kRcService, "GetLoudness"));
  CHECK(has(unknown, "HTTP/1.1 500 Internal Server Error\r\n"));
  CHECK(has(unknown, "errorCode>401"));

  std::printf("%s (%d failure(s))\n", g_fail ? "FAILED" : "ok", g_fail);
  return g_fail ? 1 : 0;
}
