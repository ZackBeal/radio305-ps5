// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 ZackBeal
#include "mdns.hpp"

#include <algorithm>
#include <cctype>

namespace sr::mdns {
namespace {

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

uint32_t get32(const uint8_t* p) {
  return (static_cast<uint32_t>(p[0]) << 24) | (static_cast<uint32_t>(p[1]) << 16) |
         (static_cast<uint32_t>(p[2]) << 8) | static_cast<uint32_t>(p[3]);
}

// Bounded DNS name decoder following compression pointers. At most 16
// jumps are followed, reserved label bits (01 and 10 at the top) are
// rejected, and the decoded name is at most 255 characters. On success
// nextPos is the offset just past the name in the original stream (just
// past the first pointer, when a pointer was followed).
bool decodeName(const uint8_t* pkt, size_t len, size_t pos, std::string& out,
                size_t& nextPos) {
  out.clear();
  size_t cur = pos;
  size_t after = 0;
  bool jumped = false;
  int jumps = 0;
  while (true) {
    if (cur >= len) return false;
    const uint8_t b = pkt[cur];
    if (b == 0) {
      nextPos = jumped ? after : cur + 1;
      return true;
    }
    if ((b & 0xC0) == 0xC0) {
      if (cur + 1 >= len) return false;
      if (!jumped) {
        after = cur + 2;
        jumped = true;
      }
      const size_t off =
          (static_cast<size_t>(b & 0x3F) << 8) | static_cast<size_t>(pkt[cur + 1]);
      if (off >= len) return false;
      if (++jumps > 16) return false;
      cur = off;
      continue;
    }
    if ((b & 0xC0) != 0) return false;  // reserved label bits 0x40 / 0x80
    const size_t labLen = b;
    if (labLen > 63) return false;
    if (cur + 1 + labLen > len) return false;
    const size_t extra = labLen + (out.empty() ? 0 : 1);
    if (out.size() + extra > 255) return false;
    if (!out.empty()) out.push_back('.');
    out.append(reinterpret_cast<const char*>(pkt + cur + 1), labLen);
    cur += 1 + labLen;
  }
}

// Append a dotted name ("_raop._tcp.local") in DNS wire form: length-prefixed
// labels, 0-terminated. Empty labels (leading/trailing/double dots) are
// skipped; labels over 63 bytes are truncated so the wire form stays valid.
// Returns false (leaving `out` untouched) when the encoded name exceeds 255 bytes.
bool encodeName(std::vector<uint8_t>& out, std::string_view dotted) {
  std::vector<uint8_t> enc;
  enc.reserve(dotted.size() + 2);
  size_t start = 0;
  while (start <= dotted.size()) {
    const size_t dot = dotted.find('.', start);
    const std::string_view label =
        dot == std::string_view::npos ? dotted.substr(start) : dotted.substr(start, dot - start);
    if (!label.empty()) {
      const size_t n = std::min(label.size(), static_cast<size_t>(63));
      enc.push_back(static_cast<uint8_t>(n));
      enc.insert(enc.end(), label.begin(), label.begin() + static_cast<std::ptrdiff_t>(n));
    }
    if (dot == std::string_view::npos) break;
    start = dot + 1;
  }
  enc.push_back(0);
  if (enc.size() > 255) return false;
  out.insert(out.end(), enc.begin(), enc.end());
  return true;
}

std::vector<uint8_t> nameRdata(std::string_view dotted) {
  std::vector<uint8_t> out;
  if (!encodeName(out, dotted)) return {};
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

bool appendRecord(std::vector<uint8_t>& out, std::string_view owner, uint16_t type, uint32_t ttl,
                  const std::vector<uint8_t>& rdata) {
  if (!encodeName(out, owner)) return false;
  put16(out, type);
  put16(out, kClassIn);
  put32(out, ttl);
  put16(out, static_cast<uint16_t>(rdata.size()));
  out.insert(out.end(), rdata.begin(), rdata.end());
  return true;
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

  // A PTR target that does not encode (over 255 bytes) fails the packet instead
  // of going out with zero-length RDATA.
  const std::vector<uint8_t> ptrRdata = nameRdata(ptrTarget);
  if (ptrRdata.empty() || !appendRecord(out, ptrOwner, kTypePtr, ttl, ptrRdata)) return {};

  const std::string fqdn = instanceFqdn(s);

  // SRV: priority(2)=0, weight(2)=0, port(2), target=hostname.
  std::vector<uint8_t> srv;
  put16(srv, 0);
  put16(srv, 0);
  put16(srv, s.port);
  if (!encodeName(srv, s.hostname)) return {};
  if (!appendRecord(out, fqdn, kTypeSrv, ttl, srv)) return {};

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
  if (!appendRecord(out, fqdn, kTypeTxt, ttl, txt)) return {};

  // A: the IPv4 address, big-endian on the wire.
  std::vector<uint8_t> a;
  put32(a, s.ipv4);
  if (!appendRecord(out, s.hostname, kTypeA, ttl, a)) return {};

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
  out.reserve(std::min<size_t>(static_cast<size_t>(qdcount), size / 5));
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

bool dnsNameEquals(std::string_view a, std::string_view b) {
  const auto stripOneDot = [](std::string_view s) {
    if (!s.empty() && s.back() == '.') s.remove_suffix(1);
    return s;
  };
  a = stripOneDot(a);
  b = stripOneDot(b);
  if (a.size() != b.size()) return false;
  const auto fold = [](char c) {
    return (c >= 'A' && c <= 'Z') ? static_cast<char>(c - 'A' + 'a') : c;
  };
  for (size_t i = 0; i < a.size(); ++i) {
    if (fold(a[i]) != fold(b[i])) return false;
  }
  return true;
}

std::vector<uint8_t> buildQuery(std::string_view qname, uint16_t qtype,
                                bool unicastResponse) {
  if (qname.empty()) return {};
  std::string_view name = qname;
  if (name.size() > 1 && name.back() == '.') name.remove_suffix(1);
  if (name.empty()) return {};

  // Validate labels and the total encoded length (length bytes plus the
  // terminating zero) before building anything.
  size_t encodedLen = 1;  // terminating zero
  size_t start = 0;
  while (start <= name.size()) {
    const size_t dot = name.find('.', start);
    const std::string_view label =
        dot == std::string_view::npos ? name.substr(start)
                                      : name.substr(start, dot - start);
    if (label.empty() || label.size() > 63) return {};
    if (label.find('\0') != std::string_view::npos) return {};
    encodedLen += 1 + label.size();
    if (encodedLen > 255) return {};
    if (dot == std::string_view::npos) break;
    start = dot + 1;
  }

  std::vector<uint8_t> out;
  out.reserve(12 + encodedLen + 4);
  put16(out, 0);  // ID (mDNS queries use 0)
  put16(out, 0);  // flags: query
  put16(out, 1);  // QDCOUNT
  put16(out, 0);  // ANCOUNT
  put16(out, 0);  // NSCOUNT
  put16(out, 0);  // ARCOUNT
  if (!encodeName(out, name)) return {};
  put16(out, qtype);
  put16(out, static_cast<uint16_t>(kClassIn | (unicastResponse ? 0x8000 : 0)));
  return out;
}

ParsedResponse parseResponse(const uint8_t* pkt, size_t len) {
  ParsedResponse out;
  if (pkt == nullptr || len < 12 || (pkt[2] & 0x80) == 0) return out;

  const uint16_t qdcount = get16(pkt + 4);
  const uint32_t rrCount =
      static_cast<uint32_t>(get16(pkt + 6)) + static_cast<uint32_t>(get16(pkt + 8)) +
      static_cast<uint32_t>(get16(pkt + 10));

  size_t pos = 12;
  for (uint16_t i = 0; i < qdcount; ++i) {
    std::string ignored;
    size_t nextPos = 0;
    if (!decodeName(pkt, len, pos, ignored, nextPos)) return out;
    if (nextPos + 4 > len) return out;  // QTYPE + QCLASS must fit
    pos = nextPos + 4;
  }

  for (uint32_t i = 0; i < rrCount; ++i) {
    std::string owner;
    size_t nextPos = 0;
    if (!decodeName(pkt, len, pos, owner, nextPos)) return out;
    pos = nextPos;
    if (pos + 10 > len) return out;  // TYPE..RDLENGTH must fit
    const uint16_t type = get16(pkt + pos);
    const uint16_t klass = get16(pkt + pos + 2);
    const uint32_t ttl = get32(pkt + pos + 4);
    const uint16_t rdlen = get16(pkt + pos + 8);
    const size_t rdata = pos + 10;
    const size_t rdataEnd = rdata + rdlen;
    if (rdataEnd > len) return out;  // truncated RDATA: keep prior records

    const bool isIn = (klass & 0x7FFF) == kClassIn;
    if (isIn && type == kTypeSrv && rdlen >= 6) {
      const size_t targetPos = rdata + 6;
      std::string target;
      size_t targetNext = 0;
      if (targetPos < rdataEnd &&
          decodeName(pkt, len, targetPos, target, targetNext) && targetNext <= rdataEnd) {
        SrvRecord rec;
        rec.name = owner;
        rec.target = std::move(target);
        rec.port = get16(pkt + rdata + 4);
        rec.ttl = ttl;
        out.srvs.push_back(std::move(rec));
      }
    } else if (isIn && type == kTypeA && rdlen == 4) {
      ARecord rec;
      rec.name = owner;
      for (size_t k = 0; k < rec.ip.size(); ++k) rec.ip[k] = pkt[rdata + k];
      rec.ttl = ttl;
      out.addrs.push_back(std::move(rec));
    }
    // All other records are skipped via rdataEnd.
    pos = rdataEnd;
  }
  return out;
}

}  // namespace sr::mdns
