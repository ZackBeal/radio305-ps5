// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 ZackBeal
// mdns: announce/byebye packet building, question parsing, query answering.
#include <cstdint>
#include <cstdio>
#include <string>
#include <vector>

#include "mdns/mdns.hpp"

using namespace sr::mdns;
static int g_fail = 0;
#define CHECK(c) \
  do { if (!(c)) { std::fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); ++g_fail; } } while (0)

static uint16_t get16(const std::vector<uint8_t>& p, size_t off) {
  return static_cast<uint16_t>((static_cast<uint16_t>(p[off]) << 8) | p[off + 1]);
}

static uint32_t get32(const std::vector<uint8_t>& p, size_t off) {
  return (static_cast<uint32_t>(p[off]) << 24) | (static_cast<uint32_t>(p[off + 1]) << 16) |
         (static_cast<uint32_t>(p[off + 2]) << 8) | static_cast<uint32_t>(p[off + 3]);
}

// The dotted name in DNS wire form (length-prefixed labels, 0-terminated),
// built independently here so the checks do not just mirror the code.
static std::string encodedName(const std::string& dotted) {
  std::string out;
  size_t start = 0;
  while (start <= dotted.size()) {
    const size_t dot = dotted.find('.', start);
    const std::string label =
        dot == std::string::npos ? dotted.substr(start) : dotted.substr(start, dot - start);
    if (!label.empty()) {
      out.push_back(static_cast<char>(label.size()));
      out += label;
    }
    if (dot == std::string::npos) break;
    start = dot + 1;
  }
  out.push_back('\0');
  return out;
}

static int countOccurrences(const std::string& haystack, const std::string& needle) {
  if (needle.empty()) return 0;
  int n = 0;
  size_t pos = 0;
  while ((pos = haystack.find(needle, pos)) != std::string::npos) {
    ++n;
    pos += needle.size();
  }
  return n;
}

static bool contains(const std::vector<uint8_t>& pkt, const std::string& needle) {
  return std::string(pkt.begin(), pkt.end()).find(needle) != std::string::npos;
}

struct RecInfo {
  uint16_t type;
  uint32_t ttl;
  size_t namePos;
  size_t rdataPos;
};

// Walks the answer+additional records of our own (uncompressed) packets.
static std::vector<RecInfo> recordsOf(const std::vector<uint8_t>& pkt) {
  std::vector<RecInfo> out;
  if (pkt.size() < 12) return out;
  const uint16_t count = static_cast<uint16_t>(get16(pkt, 6) + get16(pkt, 10));
  size_t pos = 12;
  for (uint16_t i = 0; i < count; ++i) {
    const size_t namePos = pos;
    while (pos < pkt.size()) {
      const uint8_t len = pkt[pos++];
      if (len == 0) break;
      pos += len;
    }
    if (pos + 10 > pkt.size()) return {};
    RecInfo rec{get16(pkt, pos), get32(pkt, pos + 4), namePos, pos + 10};
    pos += 10 + get16(pkt, pos + 8);
    out.push_back(rec);
  }
  return out;
}

// A one-question mDNS query packet for `dotted` (QTYPE PTR, QCLASS IN).
static std::vector<uint8_t> makeQuery(const std::string& dotted) {
  std::vector<uint8_t> q;
  auto put16 = [&q](uint16_t v) {
    q.push_back(static_cast<uint8_t>((v >> 8) & 0xFF));
    q.push_back(static_cast<uint8_t>(v & 0xFF));
  };
  put16(0);     // ID
  put16(0);     // flags: query
  put16(1);     // QDCOUNT
  put16(0);
  put16(0);
  put16(0);
  for (char c : encodedName(dotted)) q.push_back(static_cast<uint8_t>(c));
  put16(0x000C);  // QTYPE PTR
  put16(0x0001);  // QCLASS IN
  return q;
}

int main() {
  Service s;
  s.instance = "MyBox";
  s.serviceType = "_raop._tcp.local";
  s.hostname = "MyBox.local";
  s.ipv4 = 0xC0A80132;  // 192.168.1.50
  s.port = 5000;
  s.txt = {"tp=UDP", "sm=false", "et=0,1"};
  s.ttl = 120;

  const std::string instanceWire = encodedName("MyBox._raop._tcp.local");

  // announcePacket: response header (ID=0, flags 0x8400, AN=1, AR=3) and the
  // instance name in both the PTR answer RDATA and the SRV record NAME.
  const auto ann = announcePacket(s);
  CHECK(!ann.empty());
  CHECK(ann.size() > 12);
  CHECK(ann[2] == 0x84 && ann[3] == 0x00);
  CHECK(get16(ann, 0) == 0);   // ID
  CHECK(get16(ann, 4) == 0);   // QDCOUNT
  CHECK(get16(ann, 6) == 1);   // ANCOUNT
  CHECK(get16(ann, 8) == 0);   // NSCOUNT
  CHECK(get16(ann, 10) == 3);  // ARCOUNT
  const std::string annStr(ann.begin(), ann.end());
  CHECK(countOccurrences(annStr, instanceWire) >= 2);
  CHECK(contains(ann, "tp=UDP"));  // TXT entry bytes ride along inside their length prefix
  // (the PTR answer RDATA position and SRV NAME position checks are below,
  // once the records have been walked)

  // The A record RDATA is the IPv4 address in big-endian.
  std::string ipWire;
  ipWire.push_back(static_cast<char>(0xC0));
  ipWire.push_back(static_cast<char>(0xA8));
  ipWire.push_back(static_cast<char>(0x01));
  ipWire.push_back(static_cast<char>(0x32));
  CHECK(contains(ann, ipWire));

  // Record order PTR, SRV, TXT, A, all at the service TTL.
  const auto annRecs = recordsOf(ann);
  CHECK(annRecs.size() == 4);
  if (annRecs.size() == 4) {
    CHECK(annRecs[0].type == 0x000C);
    CHECK(annRecs[1].type == 0x0021);
    CHECK(annRecs[2].type == 0x0010);
    CHECK(annRecs[3].type == 0x0001);
    for (const auto& r : annRecs) CHECK(r.ttl == 120);
    // The instance name is the PTR RDATA and the SRV record's NAME.
    const size_t ptrPos = annStr.find(instanceWire);
    CHECK(ptrPos != std::string::npos && annRecs[0].rdataPos == ptrPos);
    const size_t srvPos =
        ptrPos == std::string::npos ? ptrPos : annStr.find(instanceWire, ptrPos + 1);
    CHECK(srvPos != std::string::npos && annRecs[1].namePos == srvPos);
  }

  // byebyePacket: same records, TTL=0 everywhere.
  const auto bye = byebyePacket(s);
  CHECK(!bye.empty());
  const auto byeRecs = recordsOf(bye);
  CHECK(byeRecs.size() == 4);
  if (byeRecs.size() == 4) {
    CHECK(byeRecs[0].type == 0x000C && byeRecs[1].type == 0x0021);
    CHECK(byeRecs[2].type == 0x0010 && byeRecs[3].type == 0x0001);
    for (const auto& r : byeRecs) CHECK(r.ttl == 0);
  }

  // incomingQuestions: an announce packet is a response (QDCOUNT=0) -> empty.
  CHECK(incomingQuestions(ann.data(), ann.size()).empty());
  CHECK(incomingQuestions(nullptr, 0).empty());
  const uint8_t shortPkt[] = {0x00, 0x00, 0x84};
  CHECK(incomingQuestions(shortPkt, sizeof(shortPkt)).empty());

  // A crafted query for the service type decodes to that one QNAME.
  const auto query = makeQuery("_raop._tcp.local");
  const auto questions = incomingQuestions(query.data(), query.size());
  CHECK(questions.size() == 1);
  CHECK(!questions.empty() && questions[0] == "_raop._tcp.local");

  // Truncated and compression-pointer QNAMEs are refused.
  auto truncated = query;
  truncated.pop_back();
  CHECK(incomingQuestions(truncated.data(), truncated.size()).empty());
  std::vector<uint8_t> compressed(query.begin(), query.begin() + 12);
  compressed.push_back(0xC0);
  compressed.push_back(0x0C);
  compressed.insert(compressed.end(), {0x00, 0x0C, 0x00, 0x01});
  CHECK(incomingQuestions(compressed.data(), compressed.size()).empty());

  // respondTo: an exact service-type question gets a full response.
  const auto resp = respondTo(s, "_raop._tcp.local");
  CHECK(!resp.empty());
  CHECK(countOccurrences(std::string(resp.begin(), resp.end()), instanceWire) >= 1);
  const auto respRecs = recordsOf(resp);
  CHECK(respRecs.size() == 4);
  if (respRecs.size() == 4) {
    CHECK(respRecs[0].type == 0x000C);
    for (const auto& r : respRecs) CHECK(r.ttl == 120);
  }

  // DNS names are case-insensitive and may carry a trailing dot.
  CHECK(!respondTo(s, "_RAOP._TCP.LOCAL.").empty());

  // Service enumeration: the response carries our service type.
  const auto enumResp = respondTo(s, "_services._dns-sd._udp.local");
  CHECK(!enumResp.empty());
  CHECK(contains(enumResp, encodedName("_raop._tcp.local")));
  const auto enumRecs = recordsOf(enumResp);
  CHECK(enumRecs.size() == 4);
  if (enumRecs.size() == 4) {
    const std::string enumStr(enumResp.begin(), enumResp.end());
    CHECK(enumRecs[0].type == 0x000C);
    CHECK(enumRecs[0].rdataPos == enumStr.find(encodedName("_raop._tcp.local")));
  }

  // Direct instance query: a client renewing its expired SRV/TXT records
  // (TTL 120) queries the full instance FQDN. respondTo carries no QTYPE,
  // so SRV/TXT/ANY queries for this name get the full announce packet,
  // including the SRV and TXT records.
  const auto instanceResp = respondTo(s, "MyBox._raop._tcp.local");
  CHECK(!instanceResp.empty());
  CHECK(instanceResp == ann);
  const auto instanceRecs = recordsOf(instanceResp);
  CHECK(instanceRecs.size() == 4);
  if (instanceRecs.size() == 4) {
    CHECK(instanceRecs[1].type == 0x0021);  // SRV
    CHECK(instanceRecs[2].type == 0x0010);  // TXT
    for (const auto& r : instanceRecs) CHECK(r.ttl == 120);
  }
  CHECK(!respondTo(s, "MYBOX._RAOP._TCP.LOCAL.").empty());

  // Hostname query: a client resolving the SRV target asks for an A record
  // (A/ANY); it gets the full announce packet, including the A record for
  // the service IPv4 address. Same case/trailing-dot rules apply.
  const auto hostResp = respondTo(s, "MyBox.local");
  CHECK(!hostResp.empty());
  CHECK(hostResp == ann);
  CHECK(contains(hostResp, ipWire));
  CHECK(!respondTo(s, "MYBOX.LOCAL.").empty());

  // An unrelated question gets no response.
  CHECK(respondTo(s, "_http._tcp.local").empty());
  CHECK(respondTo(s, "example.local").empty());

  std::printf("%s (%d failure(s))\n", g_fail ? "FAILED" : "ok", g_fail);
  return g_fail ? 1 : 0;
}
