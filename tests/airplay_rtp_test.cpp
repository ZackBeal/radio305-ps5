// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 ZackBeal
// airplay rtp: header parsing (CSRC/extension/padding) and SequenceTracker.
#include <cstdint>
#include <cstdio>
#include <string>
#include <vector>

#include "airplay/rtp.hpp"

using namespace sr::airplay::rtp;
static int g_fail = 0;
#define CHECK(c) \
  do { if (!(c)) { std::fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); ++g_fail; } } while (0)

static void put16(std::vector<uint8_t>& out, uint16_t v) {
  out.push_back(static_cast<uint8_t>((v >> 8) & 0xFF));
  out.push_back(static_cast<uint8_t>(v & 0xFF));
}

static void put32(std::vector<uint8_t>& out, uint32_t v) {
  out.push_back(static_cast<uint8_t>((v >> 24) & 0xFF));
  out.push_back(static_cast<uint8_t>((v >> 16) & 0xFF));
  out.push_back(static_cast<uint8_t>((v >> 8) & 0xFF));
  out.push_back(static_cast<uint8_t>(v & 0xFF));
}

// Hand-built packet: byte0/byte1 given, fixed seq/timestamp/SSRC, then the
// extra header bytes (CSRCs and/or extension) and the payload, verbatim.
static std::vector<uint8_t> makePacket(uint8_t b0, uint8_t b1, const std::vector<uint8_t>& extra,
                                       const std::vector<uint8_t>& payload) {
  std::vector<uint8_t> p;
  p.push_back(b0);
  p.push_back(b1);
  put16(p, 0x1234);        // sequence
  put32(p, 0x01020304);    // timestamp (samples)
  put32(p, 0xA0B0C0D0);    // SSRC
  p.insert(p.end(), extra.begin(), extra.end());
  p.insert(p.end(), payload.begin(), payload.end());
  return p;
}

static std::vector<uint8_t> bytes(const std::string& s) {
  return std::vector<uint8_t>(s.begin(), s.end());
}

static std::string payloadStr(const Packet& pkt) {
  return std::string(reinterpret_cast<const char*>(pkt.payload), pkt.payloadSize);
}

int main() {
  // Basic: 12-byte header + "hello". Marker set, payload type 0x60 (classic
  // AirPlay audio), version 2, no CSRC/extension/padding.
  const auto basic = makePacket(0x80, 0xE0, {}, bytes("hello"));
  const auto pkt = parse(basic.data(), basic.size());
  CHECK(pkt.has_value());
  if (pkt) {
    CHECK(pkt->header.version == 2);
    CHECK(!pkt->header.padding);
    CHECK(!pkt->header.extension);
    CHECK(pkt->header.csrcCount == 0);
    CHECK(pkt->header.marker);
    CHECK(pkt->header.payloadType == 0x60);
    CHECK(pkt->header.sequence == 0x1234);
    CHECK(pkt->header.timestamp == 0x01020304);
    CHECK(pkt->header.ssrc == 0xA0B0C0D0);
    CHECK(pkt->payload == basic.data() + 12);
    CHECK(pkt->payloadSize == 5);
    CHECK(payloadStr(*pkt) == "hello");
  }

  // Header-only packet: payload may be empty.
  const auto emptyPkt = makePacket(0x80, 0x60, {}, {});
  const auto empty = parse(emptyPkt.data(), emptyPkt.size());
  CHECK(empty.has_value());
  if (empty) CHECK(empty->payloadSize == 0);

  // Too short (< 12) and null input are rejected.
  CHECK(!parse(basic.data(), 11).has_value());
  CHECK(!parse(basic.data(), 0).has_value());
  CHECK(!parse(nullptr, 0).has_value());
  CHECK(!parse(nullptr, 20).has_value());

  // Version 1 is rejected.
  const auto v1 = makePacket(0x40, 0x60, {}, bytes("hello"));
  CHECK(!parse(v1.data(), v1.size()).has_value());

  // CSRC count 2: header is 12 + 8 = 20 bytes; payload follows them.
  std::vector<uint8_t> csrcs;
  put32(csrcs, 0x11111111);
  put32(csrcs, 0x22222222);
  const auto withCsrc = makePacket(0x82, 0x60, csrcs, bytes("hello"));
  const auto csrcPkt = parse(withCsrc.data(), withCsrc.size());
  CHECK(csrcPkt.has_value());
  if (csrcPkt) {
    CHECK(csrcPkt->header.csrcCount == 2);
    CHECK(csrcPkt->payload == withCsrc.data() + 20);
    CHECK(payloadStr(*csrcPkt) == "hello");
  }
  // A packet too short for its declared CSRC list is rejected.
  CHECK(!parse(withCsrc.data(), 19).has_value());

  // Extension header: id 0xBEDE, length 1 word (4 bytes of data), so the
  // header is 12 + 4 + 4 = 20 bytes.
  std::vector<uint8_t> ext;
  put16(ext, 0xBEDE);
  put16(ext, 1);
  ext.insert(ext.end(), {0xDE, 0xAD, 0xBE, 0xEF});
  const auto withExt = makePacket(0x90, 0x60, ext, bytes("hello"));
  const auto extPkt = parse(withExt.data(), withExt.size());
  CHECK(extPkt.has_value());
  if (extPkt) {
    CHECK(extPkt->header.extension);
    CHECK(extPkt->payload == withExt.data() + 20);
    CHECK(payloadStr(*extPkt) == "hello");
  }
  // An extension that declares more words than the packet holds is rejected
  // (payload is only 1 byte, so the claimed 8 extension bytes cannot fit).
  std::vector<uint8_t> extLong;
  put16(extLong, 0xBEDE);
  put16(extLong, 2);  // claims 8 bytes, only 4 follow
  extLong.insert(extLong.end(), {0xDE, 0xAD, 0xBE, 0xEF});
  const auto badExt = makePacket(0x90, 0x60, extLong, bytes("h"));
  CHECK(!parse(badExt.data(), badExt.size()).has_value());
  // Extension bit set but no room even for id+length is rejected.
  const auto truncExt = makePacket(0x90, 0x60, {0xBE}, {});
  CHECK(!parse(truncExt.data(), truncExt.size()).has_value());

  // Padding: raw payload "hello" + 2 pad bytes + count byte (3, itself
  // included) trims back to "hello".
  std::vector<uint8_t> padded = bytes("hello");
  padded.insert(padded.end(), {0x00, 0x00, 0x03});
  const auto padPktRaw = makePacket(0xA0, 0x60, {}, padded);
  const auto padPkt = parse(padPktRaw.data(), padPktRaw.size());
  CHECK(padPkt.has_value());
  if (padPkt) {
    CHECK(padPkt->header.padding);
    CHECK(padPkt->payloadSize == 5);
    CHECK(payloadStr(*padPkt) == "hello");
  }
  // A padding count larger than the payload is rejected.
  const auto badPad = makePacket(0xA0, 0x60, {}, {0x01, 0x02, 0x0A});
  CHECK(!parse(badPad.data(), badPad.size()).has_value());

  // SequenceTracker: in-order stream.
  {
    SequenceTracker t;
    t.push(10);
    t.push(11);
    t.push(12);
    CHECK(t.ordered == 3);
    CHECK(t.gaps == 0);
    CHECK(t.duplicates == 0);
    CHECK(t.outOfOrder == 0);
    CHECK(t.haveFirst);
    CHECK(t.highest == 12);
  }

  // SequenceTracker: one missing number.
  {
    SequenceTracker t;
    t.push(10);
    t.push(12);
    CHECK(t.gaps == 1);
    CHECK(t.ordered == 2);
  }

  // SequenceTracker: the missing number arrives late and fills the hole.
  {
    SequenceTracker t;
    t.push(10);
    t.push(12);
    t.push(11);
    CHECK(t.gaps == 0);
    CHECK(t.outOfOrder == 1);
    CHECK(t.ordered == 2);
    CHECK(t.highest == 12);
  }

  // SequenceTracker: duplicate of the current highest.
  {
    SequenceTracker t;
    t.push(10);
    t.push(10);
    CHECK(t.duplicates == 1);
    CHECK(t.ordered == 1);
    CHECK(t.gaps == 0);
  }

  // SequenceTracker: wraparound at 65535 -> 0 is in order, no gap.
  {
    SequenceTracker t;
    t.push(65534);
    t.push(65535);
    t.push(0);
    t.push(1);
    CHECK(t.ordered == 4);
    CHECK(t.gaps == 0);
    CHECK(t.highest == 1);
  }

  // Extra: a hole across the wrap fills late.
  {
    SequenceTracker t;
    t.push(65535);
    t.push(1);
    CHECK(t.gaps == 1);
    t.push(0);
    CHECK(t.gaps == 0);
    CHECK(t.outOfOrder == 1);
  }

  // Sequence-jump DoS bound: a crafted jump forward is clamped to the
  // active-gap window, so the hole set never holds more than kWindow
  // entries and each push does bounded work.
  {
    SequenceTracker t;
    t.push(1000);
    t.push(static_cast<uint16_t>(1000 + 20000));
    CHECK(t.highest == static_cast<uint16_t>(1000 + 20000));
    CHECK(t.ordered == 2);
    CHECK(t.missingCount() <= static_cast<std::size_t>(SequenceTracker::kWindow));
    CHECK(t.missingCount() == static_cast<std::size_t>(SequenceTracker::kWindow));
    CHECK(t.gaps == static_cast<uint32_t>(SequenceTracker::kWindow));

    // The holes kept are the newest kWindow: the last one fills late.
    t.push(static_cast<uint16_t>(1000 + 20000 - 1));
    CHECK(t.outOfOrder == 1);
    CHECK(t.missingCount() == static_cast<std::size_t>(SequenceTracker::kWindow - 1));
    CHECK(t.gaps == static_cast<uint32_t>(SequenceTracker::kWindow - 1));

    // Repeated maximal jumps keep the set bounded and gap counts consistent.
    for (int i = 0; i < 256; ++i) {
      t.push(static_cast<uint16_t>(t.highest + 32766));
      CHECK(t.missingCount() <= static_cast<std::size_t>(SequenceTracker::kWindow));
      CHECK(t.missingCount() == static_cast<std::size_t>(t.gaps));
      CHECK(t.gaps <= static_cast<uint32_t>(SequenceTracker::kWindow));
    }
  }

  // A jump just over the window keeps only the newest kWindow holes (the
  // oldest ones are dropped by prune(), as before), and the newest hole
  // fills late as an out-of-order arrival.
  {
    SequenceTracker t;
    t.push(500);
    t.push(static_cast<uint16_t>(500 + SequenceTracker::kWindow + 10));
    CHECK(t.missingCount() == static_cast<std::size_t>(SequenceTracker::kWindow));
    CHECK(t.gaps == static_cast<uint32_t>(SequenceTracker::kWindow));
    t.push(static_cast<uint16_t>(500 + SequenceTracker::kWindow + 10 - 1));
    CHECK(t.outOfOrder == 1);
    CHECK(t.gaps == static_cast<uint32_t>(SequenceTracker::kWindow - 1));
  }

  std::printf("%s (%d failure(s))\n", g_fail ? "FAILED" : "ok", g_fail);
  return g_fail ? 1 : 0;
}
