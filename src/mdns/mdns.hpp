// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 ZackBeal
#pragma once
// Minimal mDNS (RFC 6762) responder for one advertised service: builds
// gratuitous-announce/byebye packets, parses incoming queries, and builds
// responses. Pure bytes in/out (DNS wire format, RFC 1035); the caller owns
// the sockets (multicast 224.0.0.251:5353) and threads.
#include <array>
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

namespace sr::mdns {

constexpr uint16_t kTypeA = 1;
constexpr uint16_t kTypePtr = 12;
constexpr uint16_t kTypeTxt = 16;
constexpr uint16_t kTypeSrv = 33;

struct SrvRecord {
  std::string name;
  std::string target;
  uint16_t port = 0;
  uint32_t ttl = 0;
};

struct ARecord {
  std::string name;
  std::array<uint8_t, 4> ip{};
  uint32_t ttl = 0;
};

struct ParsedResponse {
  std::vector<SrvRecord> srvs;
  std::vector<ARecord> addrs;
};

// ASCII case-insensitive comparison, ignoring one optional trailing '.'.
bool dnsNameEquals(std::string_view a, std::string_view b);

// Build a one-question mDNS query packet. Returns {} if the name is
// invalid or empty, a label exceeds 63 bytes, or the encoded name would
// exceed 255 bytes. The QCLASS is IN, with the unicast-response bit
// (0x8000) set when unicastResponse is true.
std::vector<uint8_t> buildQuery(std::string_view qname, uint16_t qtype,
                                bool unicastResponse = false);

// Parse a response packet (QR bit set), extracting SRV and A records
// from the answer, authority, and additional sections. Malformed or
// truncated records stop the walk; records already collected are kept.
ParsedResponse parseResponse(const uint8_t* pkt, size_t len);

struct Service {
  std::string instance;       // "MyBox" (human-visible)
  std::string serviceType;    // "_raop._tcp.local" (AirPlay 1 is raop)
  std::string hostname;       // "MyBox.local"
  uint32_t ipv4 = 0;          // host byte order, e.g. 0xC0A80132 for 192.168.1.50
  uint16_t port = 0;          // service port (e.g. 5000 for AirPlay)
  std::vector<std::string> txt;  // TXT record k=v entries, e.g. {"tp=UDP", "sm=false"}
  uint32_t ttl = 120;
};

// Build the packet to send on service start (gratuitous announce): one PTR
// answer (serviceType -> instance) plus SRV/TXT/A additionals. Returns the
// raw UDP payload bytes. Caller sends to 224.0.0.251:5353.
std::vector<uint8_t> announcePacket(const Service& s);

// Build a byebye packet (TTL=0 on PTR + SRV + TXT + A), sent on shutdown.
std::vector<uint8_t> byebyePacket(const Service& s);

// Parse an incoming mDNS packet. Return the list of QNAMEs (decoded to
// "label1.label2.local" form) that are questions. Return empty on parse
// error (including compression pointers in QNAMEs) or if the packet has no
// questions (it's a response).
std::vector<std::string> incomingQuestions(const uint8_t* data, size_t size);

// If `question` matches one of our advertised records (exact service type,
// or the "_services._dns-sd._udp.local" enumeration query), build the
// response packet with PTR+SRV+TXT+A records. Returns empty if no match.
std::vector<uint8_t> respondTo(const Service& s, std::string_view question);

}  // namespace sr::mdns
