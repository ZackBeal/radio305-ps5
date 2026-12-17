// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 ZackBeal
#pragma once
// SSDP (UPnP discovery) responder for the DLNA PoC: builds/answers the
// multicast NOTIFY and unicast M-SEARCH packets that announce a
// MediaRenderer. Text in/out only; the caller owns the sockets. (friendlyName
// goes in the device description XML, not on the SSDP wire.)
#include <string>
#include <string_view>
#include <vector>

namespace sr::dlna {

struct SsdpConfig {
  std::string uuid;           // e.g. "uuid:11111111-2222-3333-4444-555555555555"
  std::string friendlyName;   // e.g. "Radio 305"
  std::string descriptionUrl; // e.g. "http://192.168.1.50:49200/desc.xml"
  int announceIntervalSec = 1800;
};

// One SSDP packet to send. The caller picks the destination: for M-SEARCH
// responses the searcher's unicast address, for NOTIFY (alive/byebye) the
// multicast group 239.255.255.250:1900.
struct SsdpPacket {
  std::string body;  // full HTTP-like text
};

class Ssdp {
 public:
  explicit Ssdp(SsdpConfig cfg);

  // The three NOTIFY alive packets (one per notification type:
  // upnp:rootdevice, the uuid itself, urn:schemas-upnp-org:device:MediaRenderer:1).
  std::vector<SsdpPacket> alivePackets() const;

  // Same three, as byebye (NTS: ssdp:byebye, no CACHE-CONTROL/LOCATION/SERVER).
  std::vector<SsdpPacket> byebyePackets() const;

  // Parses an incoming M-SEARCH datagram; returns the response packets to
  // send, or empty if the search is not for us (wrong first line, missing or
  // wrong MAN, missing ST, or an ST we do not advertise). MAN ("ssdp:discover",
  // quotes optional) and the ST are compared case-insensitively; the ST must
  // match an advertised type exactly (no prefix/wildcard). Accepted STs:
  // "ssdp:all", "upnp:rootdevice",
  // "urn:schemas-upnp-org:device:MediaRenderer:1", and our own uuid.
  std::vector<SsdpPacket> onSearch(std::string_view datagram) const;

 private:
  SsdpConfig cfg_;
};

}  // namespace sr::dlna
