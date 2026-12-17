// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 ZackBeal
// dlna::soap: SOAPAction parsing, envelope parsing and response building.
#include <cstdio>
#include <string>

#include "dlna/soap.hpp"

using namespace sr::dlna::soap;
static int g_fail = 0;
#define CHECK(c) \
  do { if (!(c)) { std::fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); ++g_fail; } } while (0)

static bool has(const std::string& s, const std::string& needle) {
  return s.find(needle) != std::string::npos;
}

static const char* kService = "urn:schemas-upnp-org:service:AVTransport:1";

static std::string envelope(const std::string& inner) {
  return "<?xml version=\"1.0\" encoding=\"utf-8\"?>\n"
         "<s:Envelope xmlns:s=\"http://schemas.xmlsoap.org/soap/envelope/\"\n"
         "            s:encodingStyle=\"http://schemas.xmlsoap.org/soap/encoding/\">\n"
         "  <s:Body>\n" +
         inner +
         "  </s:Body>\n"
         "</s:Envelope>\n";
}

int main() {
  // parseSoapAction: quoted and unquoted values.
  const auto quoted = parseSoapAction("\"urn:schemas-upnp-org:service:AVTransport:1#SetAVTransportURI\"");
  CHECK(quoted.has_value());
  CHECK(quoted && quoted->serviceType == kService);
  CHECK(quoted && quoted->action == "SetAVTransportURI");
  const auto plain = parseSoapAction("urn:schemas-upnp-org:service:AVTransport:1#Play");
  CHECK(plain && plain->serviceType == kService && plain->action == "Play");

  // parseSoapAction: no '#', or an empty side, is malformed.
  CHECK(!parseSoapAction("urn:schemas-upnp-org:service:AVTransport:1SetAVTransportURI"));
  CHECK(!parseSoapAction(""));
  CHECK(!parseSoapAction("#Play"));
  CHECK(!parseSoapAction("urn:schemas-upnp-org:service:AVTransport:1#"));

  // parseEnvelope on the SetAVTransportURI example.
  const auto req = parseEnvelope(envelope(
      "    <u:SetAVTransportURI xmlns:u=\"urn:schemas-upnp-org:service:AVTransport:1\">\n"
      "      <InstanceID>0</InstanceID>\n"
      "      <CurrentURI>http://x.y/track.wav</CurrentURI>\n"
      "      <CurrentURIMetaData></CurrentURIMetaData>\n"
      "    </u:SetAVTransportURI>\n"));
  CHECK(req.has_value());
  CHECK(req && req->id.action == "SetAVTransportURI");
  CHECK(req && req->id.serviceType == kService);
  CHECK(req && req->arg("InstanceID") == "0");
  CHECK(req && req->arg("CurrentURI") == "http://x.y/track.wav");
  CHECK(req && req->arg("CurrentURIMetaData") == "");
  CHECK(req && req->arg("NoSuchArg") == "");

  // parseEnvelope unescapes &amp; (and friends) in values, and trims them.
  const auto esc = parseEnvelope(envelope(
      "    <u:SetAVTransportURI xmlns:u=\"urn:schemas-upnp-org:service:AVTransport:1\">"
      "<CurrentURI>  http://x.y/?a=1&amp;b=&lt;2&gt;  </CurrentURI>"
      "</u:SetAVTransportURI>\n"));
  CHECK(esc && esc->arg("CurrentURI") == "http://x.y/?a=1&b=<2>");

  // parseEnvelope resolves the action's own prefix, not just the first xmlns
  // attribute on the element.
  const auto prefixed = parseEnvelope(envelope(
      "    <u:Play xmlns:x=\"urn:other\" xmlns:u=\"" + std::string(kService) + "\"></u:Play>\n"));
  CHECK(prefixed && prefixed->id.serviceType == kService);

  // ... and inherits a binding declared on Body or Envelope.
  const auto fromBody = parseEnvelope(
      "<s:Envelope xmlns:s=\"http://schemas.xmlsoap.org/soap/envelope/\">"
      "<s:Body xmlns:u=\"" + std::string(kService) + "\"><u:Play/></s:Body></s:Envelope>");
  CHECK(fromBody && fromBody->id.serviceType == kService);
  const auto fromEnvelope = parseEnvelope(
      "<s:Envelope xmlns:s=\"http://schemas.xmlsoap.org/soap/envelope/\" xmlns:u=\"" +
      std::string(kService) + "\"><s:Body><u:Play/></s:Body></s:Envelope>");
  CHECK(fromEnvelope && fromEnvelope->id.serviceType == kService);

  // The default namespace applies to an unprefixed action.
  const auto defaultNs = parseEnvelope(
      "<s:Envelope xmlns:s=\"http://schemas.xmlsoap.org/soap/envelope/\">"
      "<s:Body><Play xmlns=\"" + std::string(kService) + "\"/></s:Body></s:Envelope>");
  CHECK(defaultNs && defaultNs->id.serviceType == kService);

  // parseEnvelope without a Body (or without an action element) fails.
  CHECK(!parseEnvelope("<s:Envelope xmlns:s=\"http://schemas.xmlsoap.org/soap/envelope/\"></s:Envelope>"));
  CHECK(!parseEnvelope(""));
  CHECK(!parseEnvelope(envelope("    <!-- no action here -->\n")));

  // buildResponse with no out-args: the response element, opened and closed.
  const ActionId id{kService, "SetAVTransportURI"};
  const std::string resp = buildResponse(id, {});
  CHECK(has(resp, "<u:SetAVTransportURIResponse xmlns:u=\"urn:schemas-upnp-org:service:AVTransport:1\">"));
  CHECK(has(resp, "</u:SetAVTransportURIResponse>"));
  CHECK(has(resp, "<s:Envelope") && has(resp, "</s:Envelope>"));

  // buildResponse XML-escapes arg values.
  const std::string respArgs = buildResponse(id, {{"InstanceID", "0"}, {"Detail", "a<b&c"}});
  CHECK(has(respArgs, "<InstanceID>0</InstanceID>"));
  CHECK(has(respArgs, "<Detail>a&lt;b&amp;c</Detail>"));
  CHECK(!has(respArgs, "a<b"));

  // buildFault: code and description inside a well-formed envelope.
  const std::string fault = buildFault(401, "Invalid Action");
  CHECK(has(fault, "<s:Envelope") && has(fault, "</s:Envelope>"));
  CHECK(has(fault, "<errorCode>401</errorCode>"));
  CHECK(has(fault, "<errorDescription>Invalid Action</errorDescription>"));
  CHECK(has(fault, "<s:Fault>") && has(fault, "</s:Fault>"));

  std::printf("%s (%d failure(s))\n", g_fail ? "FAILED" : "ok", g_fail);
  return g_fail ? 1 : 0;
}
