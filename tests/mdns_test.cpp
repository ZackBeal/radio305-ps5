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

static void appendU16(std::vector<uint8_t>& p, uint16_t v) {
  p.push_back(static_cast<uint8_t>((v >> 8) & 0xFF));
  p.push_back(static_cast<uint8_t>(v & 0xFF));
}

static void appendU32(std::vector<uint8_t>& p, uint32_t v) {
  p.push_back(static_cast<uint8_t>((v >> 24) & 0xFF));
  p.push_back(static_cast<uint8_t>((v >> 16) & 0xFF));
  p.push_back(static_cast<uint8_t>((v >> 8) & 0xFF));
  p.push_back(static_cast<uint8_t>(v & 0xFF));
}

static void appendWire(std::vector<uint8_t>& p, const std::string& dotted) {
  for (char c : encodedName(dotted)) p.push_back(static_cast<uint8_t>(c));
}

static void appendPtr(std::vector<uint8_t>& p, uint16_t off) {
  p.push_back(static_cast<uint8_t>(0xC0 | ((off >> 8) & 0x3F)));
  p.push_back(static_cast<uint8_t>(off & 0xFF));
}

static void appendHeader(std::vector<uint8_t>& p, uint16_t flags, uint16_t qd, uint16_t an,
                         uint16_t ns, uint16_t ar) {
  appendU16(p, 0);
  appendU16(p, flags);
  appendU16(p, qd);
  appendU16(p, an);
  appendU16(p, ns);
  appendU16(p, ar);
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

  // Record type constants.
  CHECK(kTypeA == 1);
  CHECK(kTypePtr == 12);
  CHECK(kTypeTxt == 16);
  CHECK(kTypeSrv == 33);

  // dnsNameEquals: ASCII case-insensitive, one optional trailing dot.
  CHECK(dnsNameEquals("_raop._tcp.local", "_RAOP._TCP.LOCAL"));
  CHECK(dnsNameEquals("MyBox.local", "mybox.local."));
  CHECK(dnsNameEquals("a.local.", "A.LOCAL"));
  CHECK(dnsNameEquals("", ""));
  CHECK(!dnsNameEquals("a.local..", "a.local"));
  CHECK(!dnsNameEquals("a.local", "b.local"));
  CHECK(!dnsNameEquals("a.local", "a.localx"));
  CHECK(!dnsNameEquals("a..local", "a.local"));

  // buildQuery: header, encoded name, QTYPE, QCLASS (QM default, QU bit).
  {
    const auto q = buildQuery("_dacp._tcp.local", kTypePtr);
    CHECK(!q.empty());
    CHECK(q.size() == 12 + encodedName("_dacp._tcp.local").size() + 4);
    if (q.size() >= 16) {
      CHECK(get16(q, 0) == 0);   // ID
      CHECK(get16(q, 2) == 0);   // flags: query
      CHECK(get16(q, 4) == 1);   // QDCOUNT
      CHECK(get16(q, 6) == 0);   // ANCOUNT
      CHECK(get16(q, 8) == 0);   // NSCOUNT
      CHECK(get16(q, 10) == 0);  // ARCOUNT
      CHECK(get16(q, q.size() - 4) == kTypePtr);
      CHECK(get16(q, q.size() - 2) == 0x0001);  // QCLASS IN, multicast response
    }
    const auto qu = buildQuery("_dacp._tcp.local", kTypeSrv, true);
    CHECK(!qu.empty());
    if (qu.size() >= 4) {
      CHECK(get16(qu, qu.size() - 4) == kTypeSrv);
      CHECK(get16(qu, qu.size() - 2) == 0x8001);  // QU bit set
    }
    // Roundtrip through incomingQuestions, and a single trailing dot.
    const auto rt = incomingQuestions(q.data(), q.size());
    CHECK(rt.size() == 1 && rt[0] == "_dacp._tcp.local");
    CHECK(buildQuery("_dacp._tcp.local.", kTypePtr) == q);
  }

  // buildQuery: invalid names are refused.
  CHECK(buildQuery("", kTypePtr).empty());
  CHECK(buildQuery(".", kTypePtr).empty());
  CHECK(buildQuery(".local", kTypePtr).empty());       // leading dot
  CHECK(buildQuery("a..local", kTypePtr).empty());     // empty label
  CHECK(buildQuery("a.local..", kTypePtr).empty());    // empty trailing label
  CHECK(buildQuery(std::string(64, 'a') + ".local", kTypePtr).empty());  // label > 63
  {
    // Encoded form over 255 bytes with every label within 63 bytes.
    std::string longName;
    for (int i = 0; i < 4; ++i) {
      if (i) longName.push_back('.');
      longName += std::string(63, 'a');
    }
    CHECK(buildQuery(longName, kTypePtr).empty());
    // Exactly 255 encoded bytes is accepted: 3*64 + 62 + terminator.
    const std::string maxName = std::string(63, 'a') + "." + std::string(63, 'b') + "." +
                                std::string(63, 'c') + "." + std::string(61, 'd');
    CHECK(buildQuery(maxName, kTypePtr).size() == 12 + 255 + 4);
  }

  // parseResponse: SRV + A with compression pointers, a question to skip,
  // an unknown TXT record to skip, and a TTL=0 (goodbye) A record.
  {
    std::vector<uint8_t> pkt;
    appendHeader(pkt, 0x8400, 1, 2, 1, 1);  // QD=1, AN=2, NS=1, AR=1
    appendWire(pkt, "_dacp._tcp.local");    // question name at offset 12
    appendU16(pkt, kTypePtr);
    appendU16(pkt, 0x8001);
    // AN1: SRV, owner = pointer to the question name, cache-flush class.
    appendPtr(pkt, 12);
    appendU16(pkt, kTypeSrv);
    appendU16(pkt, 0x8001);
    appendU32(pkt, 120);
    const size_t srvRdlenPos = pkt.size();
    appendU16(pkt, 0);  // rdlength patched below
    appendU16(pkt, 0);  // priority
    appendU16(pkt, 0);  // weight
    appendU16(pkt, 3689);
    const size_t srvTargetPos = pkt.size();
    pkt.push_back(6);  // "iPhone"
    pkt.insert(pkt.end(), {'i', 'P', 'h', 'o', 'n', 'e'});
    appendPtr(pkt, 12);  // ... ._dacp._tcp.local via the question name
    pkt[srvRdlenPos] = 0;
    pkt[srvRdlenPos + 1] = static_cast<uint8_t>(pkt.size() - (srvRdlenPos + 2));
    // AN2: A, owner = pointer to the SRV target name (a pointer chain).
    appendPtr(pkt, static_cast<uint16_t>(srvTargetPos));
    appendU16(pkt, kTypeA);
    appendU16(pkt, 1);
    appendU32(pkt, 60);
    appendU16(pkt, 4);
    pkt.insert(pkt.end(), {192, 168, 1, 20});
    // NS1: TXT (unknown to the parser), skipped via rdataEnd.
    appendPtr(pkt, 12);
    appendU16(pkt, kTypeTxt);
    appendU16(pkt, 1);
    appendU32(pkt, 120);
    appendU16(pkt, 3);
    pkt.insert(pkt.end(), {2, 'a', 'b'});
    // AR1: A goodbye record with TTL=0, still reported with ttl 0.
    appendPtr(pkt, static_cast<uint16_t>(srvTargetPos));
    appendU16(pkt, kTypeA);
    appendU16(pkt, 1);
    appendU32(pkt, 0);
    appendU16(pkt, 4);
    pkt.insert(pkt.end(), {192, 168, 1, 21});

    const auto parsed = parseResponse(pkt.data(), pkt.size());
    CHECK(parsed.srvs.size() == 1);
    if (parsed.srvs.size() == 1) {
      CHECK(parsed.srvs[0].name == "_dacp._tcp.local");
      CHECK(parsed.srvs[0].target == "iPhone._dacp._tcp.local");
      CHECK(parsed.srvs[0].port == 3689);
      CHECK(parsed.srvs[0].ttl == 120);
    }
    CHECK(parsed.addrs.size() == 2);
    if (parsed.addrs.size() == 2) {
      CHECK(parsed.addrs[0].name == "iPhone._dacp._tcp.local");
      CHECK(parsed.addrs[0].ip[0] == 192 && parsed.addrs[0].ip[1] == 168 &&
            parsed.addrs[0].ip[2] == 1 && parsed.addrs[0].ip[3] == 20);
      CHECK(parsed.addrs[0].ttl == 60);
      CHECK(parsed.addrs[1].ip[3] == 21);
      CHECK(parsed.addrs[1].ttl == 0);  // goodbye
    }
  }

  // parseResponse: queries, null, and short packets yield nothing.
  {
    const auto q = buildQuery("_dacp._tcp.local", kTypePtr);
    const auto parsed = parseResponse(q.data(), q.size());
    CHECK(parsed.srvs.empty() && parsed.addrs.empty());
    CHECK(parseResponse(nullptr, 0).srvs.empty());
    const uint8_t shortPkt[] = {0x00, 0x00, 0x84, 0x00};
    CHECK(parseResponse(shortPkt, sizeof(shortPkt)).addrs.empty());
  }

  // parseResponse: a cyclic compression pointer is rejected, whether in
  // the owner name or in the SRV target.
  {
    std::vector<uint8_t> pkt;
    appendHeader(pkt, 0x8400, 0, 1, 0, 0);
    appendPtr(pkt, 12);  // owner points at itself
    appendU16(pkt, kTypeA);
    appendU16(pkt, 1);
    appendU32(pkt, 60);
    appendU16(pkt, 4);
    pkt.insert(pkt.end(), {127, 0, 0, 1});
    const auto parsed = parseResponse(pkt.data(), pkt.size());
    CHECK(parsed.srvs.empty() && parsed.addrs.empty());

    std::vector<uint8_t> pkt2;
    appendHeader(pkt2, 0x8400, 0, 1, 0, 0);
    appendWire(pkt2, "host.local");
    appendU16(pkt2, kTypeSrv);
    appendU16(pkt2, 1);
    appendU32(pkt2, 120);
    appendU16(pkt2, 8);
    appendU16(pkt2, 0);
    appendU16(pkt2, 0);
    appendU16(pkt2, 5000);
    appendPtr(pkt2, static_cast<uint16_t>(pkt2.size()));  // target points at itself
    const auto parsed2 = parseResponse(pkt2.data(), pkt2.size());
    CHECK(parsed2.srvs.empty());
  }

  // parseResponse: reserved label bits are rejected.
  {
    std::vector<uint8_t> pkt;
    appendHeader(pkt, 0x8400, 0, 1, 0, 0);
    pkt.push_back(0x40);  // reserved label bits 01
    pkt.push_back('x');
    pkt.push_back(0);
    appendU16(pkt, kTypeA);
    appendU16(pkt, 1);
    appendU32(pkt, 60);
    appendU16(pkt, 4);
    pkt.insert(pkt.end(), {127, 0, 0, 1});
    CHECK(parseResponse(pkt.data(), pkt.size()).addrs.empty());
  }

  // parseResponse: truncated records yield no bogus record, and a valid
  // record before a truncated one is kept.
  {
    std::vector<uint8_t> pkt;
    appendHeader(pkt, 0x8400, 0, 1, 0, 0);
    appendWire(pkt, "host.local");
    appendU16(pkt, kTypeSrv);
    appendU16(pkt, 1);
    appendU32(pkt, 120);
    appendU16(pkt, 20);  // rdlength claims more than the packet holds
    appendU16(pkt, 0);
    appendU16(pkt, 0);
    appendU16(pkt, 5000);
    CHECK(parseResponse(pkt.data(), pkt.size()).srvs.empty());

    std::vector<uint8_t> pkt2;
    appendHeader(pkt2, 0x8400, 0, 2, 0, 0);
    appendWire(pkt2, "host.local");
    appendU16(pkt2, kTypeA);
    appendU16(pkt2, 1);
    appendU32(pkt2, 60);
    appendU16(pkt2, 4);
    pkt2.insert(pkt2.end(), {10, 0, 0, 9});
    appendWire(pkt2, "host.local");
    appendU16(pkt2, kTypeA);
    appendU16(pkt2, 1);
    appendU32(pkt2, 60);
    appendU16(pkt2, 4);
    pkt2.insert(pkt2.end(), {10, 0});  // truncated RDATA
    const auto parsed = parseResponse(pkt2.data(), pkt2.size());
    CHECK(parsed.addrs.size() == 1);
    if (parsed.addrs.size() == 1) CHECK(parsed.addrs[0].ip[3] == 9);
  }

  // parseResponse: non-IN classes are not extracted.
  {
    std::vector<uint8_t> pkt;
    appendHeader(pkt, 0x8400, 0, 2, 0, 0);
    appendWire(pkt, "host.local");
    appendU16(pkt, kTypeSrv);
    appendU16(pkt, 3);  // CH class
    appendU32(pkt, 120);
    appendU16(pkt, 18);
    appendU16(pkt, 0);
    appendU16(pkt, 0);
    appendU16(pkt, 5000);
    appendWire(pkt, "host.local");
    appendWire(pkt, "host.local");
    appendU16(pkt, kTypeA);
    appendU16(pkt, 0x8003);  // cache-flush bit plus CH
    appendU32(pkt, 60);
    appendU16(pkt, 4);
    pkt.insert(pkt.end(), {10, 0, 0, 9});
    const auto parsed = parseResponse(pkt.data(), pkt.size());
    CHECK(parsed.srvs.empty() && parsed.addrs.empty());
  }

  // A name that cannot be encoded (four 63-byte labels, over 255 bytes) never
  // yields a packet, neither as the announce PTR target nor as the enumeration
  // PTR target.
  {
    const std::string longName = std::string(63, 'a') + "." + std::string(63, 'b') + "." +
                                 std::string(63, 'c') + "." + std::string(63, 'd');
    Service longInst = s;
    longInst.instance = longName;
    CHECK(announcePacket(longInst).empty());
    CHECK(byebyePacket(longInst).empty());
    Service longType = s;
    longType.serviceType = longName;
    CHECK(respondTo(longType, "_services._dns-sd._udp.local").empty());
  }

  std::printf("%s (%d failure(s))\n", g_fail ? "FAILED" : "ok", g_fail);
  return g_fail ? 1 : 0;
}
