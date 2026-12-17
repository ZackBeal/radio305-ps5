// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 ZackBeal
// dlna::Ssdp: NOTIFY alive/byebye packets and M-SEARCH answers, as text.
#include <cstddef>
#include <cstdio>
#include <string>

#include "dlna/ssdp.hpp"

using namespace sr::dlna;
static int g_fail = 0;
#define CHECK(c) \
  do { if (!(c)) { std::fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); ++g_fail; } } while (0)

static bool has(const std::string& s, const std::string& needle) {
  return s.find(needle) != std::string::npos;
}

// An M-SEARCH datagram for `stText` (a full header line, so tests can vary
// the case); `manText` likewise, empty = no MAN header at all.
static std::string search(const std::string& stText, const std::string& manText = "MAN: \"ssdp:discover\"\r\n") {
  return "M-SEARCH * HTTP/1.1\r\nHOST: 239.255.255.250:1900\r\n" + manText + "MX: 2\r\n" + stText + "\r\n";
}

int main() {
  const std::string uuid = "uuid:11111111-2222-3333-4444-555555555555";
  const std::string loc = "http://192.168.1.50:49200/desc.xml";
  const std::string mediaRenderer = "urn:schemas-upnp-org:device:MediaRenderer:1";
  const std::string avTransport = "urn:schemas-upnp-org:service:AVTransport:1";
  const std::string connectionManager = "urn:schemas-upnp-org:service:ConnectionManager:1";
  const std::string renderingControl = "urn:schemas-upnp-org:service:RenderingControl:1";
  const std::string services[3] = {avTransport, connectionManager, renderingControl};
  SsdpConfig cfg;
  cfg.uuid = uuid;
  cfg.friendlyName = "Radio 305";
  cfg.descriptionUrl = loc;
  const Ssdp ssdp(cfg);

  // Alive: six packets, rootdevice first, exact wire format.
  const auto alive = ssdp.alivePackets();
  CHECK(alive.size() == 6);
  CHECK(alive[0].body ==
        "NOTIFY * HTTP/1.1\r\nHOST: 239.255.255.250:1900\r\nCACHE-CONTROL: max-age=1800\r\nLOCATION: " + loc +
            "\r\nNT: upnp:rootdevice\r\nNTS: ssdp:alive\r\nSERVER: Linux/5.0 UPnP/1.0 Radio305/0.1\r\nUSN: " + uuid +
            "::upnp:rootdevice\r\n\r\n");
  CHECK(has(alive[1].body, "NT: " + uuid + "\r\n") && has(alive[1].body, "USN: " + uuid + "\r\n") &&
        has(alive[1].body, "LOCATION: " + loc + "\r\n") && has(alive[1].body, "NTS: ssdp:alive\r\n") &&
        has(alive[1].body, "CACHE-CONTROL: max-age=1800\r\n"));
  CHECK(has(alive[2].body, "NT: " + mediaRenderer + "\r\n") &&
        has(alive[2].body, "USN: " + uuid + "::" + mediaRenderer + "\r\n") &&
        has(alive[2].body, "LOCATION: " + loc + "\r\n"));
  // The three UPnP 1.0 services follow, each USN = uuid + "::" + serviceType.
  for (size_t i = 0; i < 3; ++i) {
    CHECK(has(alive[3 + i].body, "NT: " + services[i] + "\r\n") &&
          has(alive[3 + i].body, "USN: " + uuid + "::" + services[i] + "\r\n") &&
          has(alive[3 + i].body, "LOCATION: " + loc + "\r\n") &&
          has(alive[3 + i].body, "NTS: ssdp:alive\r\n"));
  }

  // Byebye: same NT/USN pairing, no CACHE-CONTROL/LOCATION/SERVER.
  const auto byebye = ssdp.byebyePackets();
  CHECK(byebye.size() == 6);
  CHECK(byebye[2].body ==
        "NOTIFY * HTTP/1.1\r\nHOST: 239.255.255.250:1900\r\nNT: " + mediaRenderer +
            "\r\nNTS: ssdp:byebye\r\nUSN: " + uuid + "::" + mediaRenderer + "\r\n\r\n");
  for (size_t i = 0; i < byebye.size(); ++i) {
    CHECK(has(byebye[i].body, "NTS: ssdp:byebye\r\n") && has(byebye[i].body, "HOST: 239.255.255.250:1900\r\n") &&
          !has(byebye[i].body, "CACHE-CONTROL") && !has(byebye[i].body, "LOCATION") &&
          !has(byebye[i].body, "SERVER"));
  }
  CHECK(has(byebye[0].body, "NT: upnp:rootdevice\r\n") && has(byebye[0].body, "USN: " + uuid + "::upnp:rootdevice\r\n"));
  CHECK(has(byebye[1].body, "NT: " + uuid + "\r\n") && has(byebye[1].body, "USN: " + uuid + "\r\n"));
  for (size_t i = 0; i < 3; ++i) {
    CHECK(has(byebye[3 + i].body, "NT: " + services[i] + "\r\n") &&
          has(byebye[3 + i].body, "USN: " + uuid + "::" + services[i] + "\r\n"));
  }

  // M-SEARCH ssdp:all: one reply per advertised NT, ST = that NT.
  const auto all = ssdp.onSearch(search("ST: ssdp:all"));
  CHECK(all.size() == 6);
  CHECK(has(all[0].body, "ST: upnp:rootdevice\r\n") && has(all[0].body, "USN: " + uuid + "::upnp:rootdevice\r\n"));
  CHECK(has(all[1].body, "ST: " + uuid + "\r\n") && has(all[1].body, "USN: " + uuid + "\r\n"));
  CHECK(has(all[2].body, "ST: " + mediaRenderer + "\r\n") &&
        has(all[2].body, "USN: " + uuid + "::" + mediaRenderer + "\r\n"));
  for (size_t i = 0; i < 3; ++i) {
    CHECK(has(all[3 + i].body, "ST: " + services[i] + "\r\n") &&
          has(all[3 + i].body, "USN: " + uuid + "::" + services[i] + "\r\n"));
  }
  for (const auto& p : all) {
    CHECK(has(p.body, "HTTP/1.1 200 OK\r\n") && has(p.body, "LOCATION: " + loc + "\r\n") &&
          has(p.body, "CACHE-CONTROL: max-age=1800\r\n") && has(p.body, "EXT:\r\n") &&
          has(p.body, "SERVER: Linux/5.0 UPnP/1.0 Radio305/0.1\r\n"));
  }

  // M-SEARCH for one type: exactly one reply, exact wire format.
  const auto mr = ssdp.onSearch(search("ST: " + mediaRenderer));
  CHECK(mr.size() == 1);
  CHECK(mr[0].body ==
        "HTTP/1.1 200 OK\r\nCACHE-CONTROL: max-age=1800\r\nEXT:\r\nLOCATION: " + loc +
            "\r\nSERVER: Linux/5.0 UPnP/1.0 Radio305/0.1\r\nST: " + mediaRenderer + "\r\nUSN: " + uuid + "::" +
            mediaRenderer + "\r\n\r\n");
  const auto root = ssdp.onSearch(search("ST: upnp:rootdevice"));
  CHECK(root.size() == 1 && has(root[0].body, "ST: upnp:rootdevice\r\n") &&
        has(root[0].body, "USN: " + uuid + "::upnp:rootdevice\r\n"));
  const auto self = ssdp.onSearch(search("ST: " + uuid));
  CHECK(self.size() == 1 && has(self[0].body, "ST: " + uuid + "\r\n") && has(self[0].body, "USN: " + uuid + "\r\n"));

  // Exact ST match for each service type: one reply, ST = the service type
  // and USN = uuid + "::" + serviceType.
  for (const std::string& svc : services) {
    const auto one = ssdp.onSearch(search("ST: " + svc));
    CHECK(one.size() == 1);
    if (one.size() == 1) {
      CHECK(has(one[0].body, "ST: " + svc + "\r\n"));
      CHECK(has(one[0].body, "USN: " + uuid + "::" + svc + "\r\n"));
      CHECK(has(one[0].body, "LOCATION: " + loc + "\r\n"));
    }
  }

  // Not for us: wrong/missing MAN, an ST we don't advertise, no ST,
  // a wrong first line, and garbage. MAN is case-insensitive and may be
  // unquoted; the ST must still match exactly (no prefix match).
  CHECK(ssdp.onSearch(search("ST: ssdp:all", "MAN: \"ssdp:other\"\r\n")).empty());
  CHECK(ssdp.onSearch(search("ST: ssdp:all", "")).empty());
  CHECK(ssdp.onSearch(search("ST: urn:schemas-upnp-org:device:Printer:1")).empty());
  CHECK(ssdp.onSearch(search("ST: urn:schemas-upnp-org:service:AVTransport")).empty());
  CHECK(ssdp.onSearch(search("")).empty());
  CHECK(ssdp.onSearch("NOTIFY * HTTP/1.1\r\nMAN: \"ssdp:discover\"\r\nST: ssdp:all\r\n\r\n").empty());
  CHECK(ssdp.onSearch("").empty());
  CHECK(ssdp.onSearch("garbage").empty());

  // Header names are case-insensitive; values are trimmed.
  const auto lower = ssdp.onSearch(search("st: ssdp:all", "man:   \"ssdp:discover\"  \r\n"));
  CHECK(lower.size() == 6);
  const auto mixed = ssdp.onSearch(search("St:\tupnp:rootdevice"));
  CHECK(mixed.size() == 1 && has(mixed[0].body, "ST: upnp:rootdevice\r\n"));

  // Loose but still correct surface matching: unquoted MAN, lowercase
  // MAN/ST values, and extra spaces in the request line.
  CHECK(ssdp.onSearch(search("ST: ssdp:all", "MAN: ssdp:discover\r\n")).size() == 6);
  CHECK(ssdp.onSearch(search("ST: UPNP:ROOTDEVICE", "MAN: SSDP:Discover\r\n")).size() == 1);
  CHECK(ssdp.onSearch(search("ST: URN:SCHEMAS-UPNP-ORG:SERVICE:AVTRANSPORT:1")).size() == 1);
  CHECK(ssdp.onSearch("M-SEARCH  *  HTTP/1.1\r\nMAN: ssdp:discover\r\nST: ssdp:all\r\n\r\n").size() == 6);

  // A different max-age goes out verbatim.
  SsdpConfig cfg2 = cfg;
  cfg2.announceIntervalSec = 120;
  CHECK(has(Ssdp(cfg2).alivePackets()[0].body, "CACHE-CONTROL: max-age=120\r\n"));

  std::printf("%s (%d failure(s))\n", g_fail ? "FAILED" : "ok", g_fail);
  return g_fail ? 1 : 0;
}
