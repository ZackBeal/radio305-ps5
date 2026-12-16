// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 ZackBeal
#include "mdns.hpp"

#include <algorithm>
#include <cctype>

namespace sr::mdns {
namespace {

// DNS record types we build.
constexpr uint16_t kTypeA = 0x0001;
constexpr uint16_t kTypeTxt = 0x0010;
constexpr uint16_t kTypePtr = 0x000C;
constexpr uint16_t kTypeSrv = 0x0021;
constexpr uint16_t kClassIn = 0x0001;

constexpr const char* kEnumeration = "_services._dns-sd._udp.local";

void put16(std::vector<uint8_t>& out, uint16_t v) {
  out.push_back(static_cast<uint8_t>((v >> 8) & 0xFF));
  out.push_back(static_cast<uint8_t>(v & 0xFF));
}

void put32(std::vector<uint8_t>& out, uint32_t v) {
  out.push_back(static_cast<uint8_t>((v >> 24) & 0xFF));
  out.push_back(static_cast<uint8_t>((v >> 16) & 0xFF));
  out.push_back(static_cast<uint8_t>((v >> 8) & 0xFF));
  out.push_back(static_cast<uint8_t>(v & 0xFF));
}

uint16_t get16(const uint8_t* p) {
  return static_cast<uint16_t>((static_cast<uint16_t>(p[0]) << 8) | p[1]);
}

// Append a dotted name ("_raop._tcp.local") in DNS wire form: length-prefixed
// labels, 0-terminated. Empty labels (leading/trailing/double dots) are
// skipped; labels over 63 bytes are truncated so the wire form stays valid.
void encodeName(std::vector<uint8_t>& out, std::string_view dotted) {
  size_t start = 0;
  while (start <= dotted.size()) {
    const size_t dot = dotted.find('.', start);
    const std::string_view label =
        dot == std::string_view::npos ? dotted.substr(start) : dotted.substr(start, dot - start);
    if (!label.empty()) {
      const size_t n = std::min(label.size(), static_cast<size_t>(63));
      out.push_back(static_cast<uint8_t>(n));
      out.insert(out.end(), label.begin(), label.begin() + static_cast<std::ptrdiff_t>(n));
    }
    if (dot == std::string_view::npos) break;
    start = dot + 1;
  }
  out.push_back(0);
}

std::vector<uint8_t> nameRdata(std::string_view dotted) {
  std::vector<uint8_t> out;
  encodeName(out, dotted);
  return out;
}

std::string stripTrailingDots(std::string_view s) {
  while (!s.empty() && s.back() == '.') s.remove_suffix(1);
  return std::string(s);
}

// "MyBox" + "_raop._tcp.local" -> "MyBox._raop._tcp.local".
std::string instanceFqdn(const Service& s) {
  const std::string inst = stripTrailingDots(s.instance);
  const std::string type = stripTrailingDots(s.serviceType);
  if (inst.empty()) return type;
  if (type.empty()) return inst;
  return inst + "." + type;
}

void appendRecord(std::vector<uint8_t>& out, std::string_view owner, uint16_t type, uint32_t ttl,
                  const std::vector<uint8_t>& rdata) {
  encodeName(out, owner);
  put16(out, type);
  put16(out, kClassIn);
  put32(out, ttl);
  put16(out, static_cast<uint16_t>(rdata.size()));
  out.insert(out.end(), rdata.begin(), rdata.end());
}

// One response packet: header (ID=0, flags=0x8400 "QR=1, AA=1", QDCOUNT=0,
// ANCOUNT=1, NSCOUNT=0, ARCOUNT=3), the PTR answer (ptrOwner -> ptrTarget),
// then SRV/TXT/A additionals for the instance. Names are never compressed;
// clients cope with the longer packets.
std::vector<uint8_t> buildPacket(const Service& s, uint32_t ttl, std::string_view ptrOwner,
                                 std::string_view ptrTarget) {
  if (s.serviceType.empty()) return {};

  std::vector<uint8_t> out;
  out.reserve(256);
  put16(out, 0);       // ID (mDNS responses always use 0)
  put16(out, 0x8400);  // flags: QR=1, AA=1
  put16(out, 0);       // QDCOUNT
  put16(out, 1);       // ANCOUNT (PTR)
  put16(out, 0);       // NSCOUNT
  put16(out, 3);       // ARCOUNT (SRV, TXT, A)

  appendRecord(out, ptrOwner, kTypePtr, ttl, nameRdata(ptrTarget));

  const std::string fqdn = instanceFqdn(s);

  // SRV: priority(2)=0, weight(2)=0, port(2), target=hostname.
  std::vector<uint8_t> srv;
  put16(srv, 0);
  put16(srv, 0);
  put16(srv, s.port);
  encodeName(srv, s.hostname);
  appendRecord(out, fqdn, kTypeSrv, ttl, srv);

  // TXT: each entry as (length byte, bytes). An empty list is one 0 byte;
  // entries over 255 bytes are truncated.
  std::vector<uint8_t> txt;
  if (s.txt.empty()) {
    txt.push_back(0);
  } else {
    for (const auto& entry : s.txt) {
      const size_t n = std::min(entry.size(), static_cast<size_t>(255));
      txt.push_back(static_cast<uint8_t>(n));
      txt.insert(txt.end(), entry.begin(), entry.begin() + static_cast<std::ptrdiff_t>(n));
    }
  }
  appendRecord(out, fqdn, kTypeTxt, ttl, txt);

  // A: the IPv4 address, big-endian on the wire.
  std::vector<uint8_t> a;
  put32(a, s.ipv4);
  appendRecord(out, s.hostname, kTypeA, ttl, a);

  return out;
}

// Lowercased, trailing-dot-stripped form for DNS (case-insensitive) matching.
std::string normalize(std::string_view name) {
  std::string out = stripTrailingDots(name);
  std::transform(out.begin(), out.end(), out.begin(),
                 [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
  return out;
}

}  // namespace

std::vector<uint8_t> announcePacket(const Service& s) {
  return buildPacket(s, s.ttl, s.serviceType, instanceFqdn(s));
}

std::vector<uint8_t> byebyePacket(const Service& s) {
  return buildPacket(s, 0, s.serviceType, instanceFqdn(s));
}

std::vector<std::string> incomingQuestions(const uint8_t* data, size_t size) {
  if (data == nullptr || size < 12) return {};
  const uint16_t qdcount = get16(data + 4);
  if (qdcount == 0) return {};  // a response, not a query

  std::vector<std::string> out;
  out.reserve(qdcount);
  size_t pos = 12;
  for (uint16_t i = 0; i < qdcount; ++i) {
    std::string name;
    while (true) {
      if (pos >= size) return {};
      const uint8_t len = data[pos++];
      if (len == 0) break;
      if ((len & 0xC0) != 0) return {};  // compression pointer / reserved: refused
      if (pos + len > size) return {};
      if (!name.empty()) name.push_back('.');
      name.append(reinterpret_cast<const char*>(data + pos), len);
      pos += len;
    }
    if (pos + 4 > size) return {};  // QTYPE + QCLASS must fit
    pos += 4;
    out.push_back(std::move(name));
  }
  return out;
}

std::vector<uint8_t> respondTo(const Service& s, std::string_view question) {
  if (s.serviceType.empty()) return {};
  const std::string q = normalize(question);
  if (q == normalize(s.serviceType)) {
    return buildPacket(s, s.ttl, s.serviceType, instanceFqdn(s));
  }
  if (q == kEnumeration) {
    // Service enumeration: answer with a PTR from the enumeration name to
    // our service type (the usual SRV/TXT/A additionals follow).
    return buildPacket(s, s.ttl, kEnumeration, s.serviceType);
  }
  // Direct queries: clients renewing SRV/TXT records query the full
  // instance FQDN once the cached records expire (TTL 120), and clients
  // resolving the target host query the hostname for an A record. This
  // API carries no QTYPE, so any query for either name gets the full
  // announce packet (PTR plus SRV/TXT/A).
  if (q == normalize(instanceFqdn(s))) {
    return announcePacket(s);
  }
  if (!s.hostname.empty() && q == normalize(s.hostname)) {
    return announcePacket(s);
  }
  return {};
}

}  // namespace sr::mdns
