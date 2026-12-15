// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 ZackBeal
// Static UPnP MediaRenderer:1 descriptors: device description + SCPDs.
#include <cstddef>
#include <cstdio>
#include <string>

#include "dlna/descriptors.hpp"

using namespace sr::dlna::descriptors;
static int g_fail = 0;
#define CHECK(c) \
  do { if (!(c)) { std::fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); ++g_fail; } } while (0)

static bool contains(const std::string& s, const std::string& needle) {
  return s.find(needle) != std::string::npos;
}

static std::size_t occurrences(const std::string& s, const std::string& needle) {
  std::size_t n = 0;
  for (std::size_t pos = 0; (pos = s.find(needle, pos)) != std::string::npos; pos += needle.size()) ++n;
  return n;
}

static bool startsWithXmlDecl(const std::string& s) {
  const std::string decl = "<?xml version=\"1.0\"";
  return s.compare(0, decl.size(), decl) == 0;
}

int main() {
  const std::string av = avTransportScpd();
  const std::string cm = connectionManagerScpd();
  const std::string rc = renderingControlScpd();

  DeviceInfo d;
  d.uuid = "uuid:1234-abcd";
  d.friendlyName = "Radio 305";
  const std::string dev = deviceDescription(d);

  // every document starts with the XML declaration
  CHECK(startsWithXmlDecl(dev));
  CHECK(startsWithXmlDecl(av));
  CHECK(startsWithXmlDecl(cm));
  CHECK(startsWithXmlDecl(rc));

  // device description: identity fields pass through, defaults included
  CHECK(contains(dev, "<deviceType>urn:schemas-upnp-org:device:MediaRenderer:1</deviceType>"));
  CHECK(contains(dev, "<friendlyName>Radio 305</friendlyName>"));
  CHECK(contains(dev, "<manufacturer>Radio 305</manufacturer>"));
  CHECK(contains(dev, "<modelName>Radio 305</modelName>"));
  CHECK(contains(dev, "<modelNumber>0.1</modelNumber>"));
  for (const char* service : {"AVTransport", "ConnectionManager", "RenderingControl"}) {
    const std::string s = service;
    CHECK(contains(dev, "<serviceType>urn:schemas-upnp-org:service:" + s + ":1</serviceType>"));
    CHECK(contains(dev, "<serviceId>urn:upnp-org:serviceId:" + s + "</serviceId>"));
    CHECK(contains(dev, "<SCPDURL>/" + s + "/scpd.xml</SCPDURL>"));
    CHECK(contains(dev, "<controlURL>/" + s + "/control</controlURL>"));
    CHECK(contains(dev, "<eventSubURL>/" + s + "/event</eventSubURL>"));
  }

  // XML escaping of user-provided strings
  DeviceInfo amp;
  amp.uuid = "1234-abcd";
  amp.friendlyName = "Tom & Jerry";
  const std::string escaped = deviceDescription(amp);
  CHECK(contains(escaped, "<friendlyName>Tom &amp; Jerry</friendlyName>"));
  CHECK(!contains(escaped, "Tom & Jerry"));
  CHECK(xmlEscape("&<>\"'") == "&amp;&lt;&gt;&quot;&apos;");

  // UDN: the "uuid:" prefix is normalised, exactly once either way
  CHECK(contains(dev, "<UDN>uuid:1234-abcd</UDN>"));
  CHECK(occurrences(dev, "<UDN>uuid:") == 1);
  CHECK(!contains(dev, "uuid:uuid:"));
  CHECK(contains(escaped, "<UDN>uuid:1234-abcd</UDN>"));
  CHECK(occurrences(escaped, "<UDN>uuid:") == 1);
  CHECK(!contains(escaped, "uuid:uuid:"));

  // AVTransport subset
  CHECK(contains(av, "<scpd xmlns=\"urn:schemas-upnp-org:service-1-0\">"));
  CHECK(contains(av, "<name>SetAVTransportURI</name>"));
  CHECK(contains(av, "<name>Play</name>"));
  CHECK(contains(av, "<name>Stop</name>"));
  CHECK(contains(av, "<name>Pause</name>"));
  CHECK(contains(av, "<name>GetTransportInfo</name>"));
  CHECK(contains(av, "<name>GetPositionInfo</name>"));
  CHECK(contains(av, "<name>GetMediaInfo</name>"));
  CHECK(contains(av, "<name>TransportState</name>"));
  CHECK(contains(av, "<defaultValue>00:00:00</defaultValue>"));

  // ConnectionManager subset: MP3, WAV and L16 sinks are all advertised,
  // exactly as the shared kSinkProtocolInfo string spells them.
  CHECK(contains(cm, "<name>GetProtocolInfo</name>"));
  CHECK(contains(cm, "<name>GetCurrentConnectionIDs</name>"));
  CHECK(contains(cm, "<name>GetCurrentConnectionInfo</name>"));
  CHECK(contains(cm, "audio/mpeg"));
  CHECK(contains(cm, "audio/wav"));
  CHECK(contains(cm, "audio/L16"));
  CHECK(contains(cm, std::string("<defaultValue>") + kSinkProtocolInfo +
                         "</defaultValue>"));

  // RenderingControl subset
  CHECK(contains(rc, "<name>GetVolume</name>"));
  CHECK(contains(rc, "<name>SetVolume</name>"));
  CHECK(contains(rc, "<name>GetMute</name>"));
  CHECK(contains(rc, "<name>SetMute</name>"));
  CHECK(contains(rc, "<allowedValueRange><minimum>0</minimum><maximum>100</maximum>"));

  std::printf("%s (%d failure(s))\n", g_fail ? "FAILED" : "ok", g_fail);
  return g_fail ? 1 : 0;
}
