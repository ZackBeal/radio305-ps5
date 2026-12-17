// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 ZackBeal
// airplay jitter: priming, in-order and out-of-order delivery, wraparound,
// duplicates, resend ranges, loss advance and FLUSH.
#undef NDEBUG
#include <cassert>
#include <cstddef>
#include <cstdint>
#include <vector>

#include "airplay/jitter.hpp"

using sr::airplay::JitterBuffer;
using sr::airplay::PopStatus;
using sr::airplay::ResendRange;

// Payload is the two sequence bytes plus a tag byte, so tests can tell
// packets (and surviving copies after a duplicate) apart.
static bool pushPkt(JitterBuffer& jb, uint16_t seq,
                    std::vector<ResendRange>* missingOut = nullptr) {
  const uint8_t data[3] = {static_cast<uint8_t>(seq & 0xFF),
                           static_cast<uint8_t>((seq >> 8) & 0xFF),
                           static_cast<uint8_t>(0xA0)};
  const uint32_t ts = static_cast<uint32_t>(seq) * 352u + 7u;
  return jb.push(seq, ts, data, sizeof(data), missingOut);
}

static void expectReady(JitterBuffer& jb, uint16_t seq) {
  const auto r = jb.pop();
  assert(r.status == PopStatus::Ready);
  assert(r.seq == seq);
  assert(r.timestamp == static_cast<uint32_t>(seq) * 352u + 7u);
  assert(r.data.size() == 3);
  assert(r.data[0] == static_cast<uint8_t>(seq & 0xFF));
  assert(r.data[1] == static_cast<uint8_t>((seq >> 8) & 0xFF));
  assert(r.data[2] == 0xA0);
}

static void expectWaiting(JitterBuffer& jb, uint16_t seq) {
  const auto r = jb.pop();
  assert(r.status == PopStatus::Waiting);
  assert(r.seq == seq);
  assert(r.data.empty());
}

int main() {
  // Constructor clamps targetFill to [1, kCapacity / 2].
  {
    JitterBuffer lo(0);
    assert(lo.targetFill() == 1);
    JitterBuffer hi(10000);
    assert(hi.targetFill() == JitterBuffer::kCapacity / 2);
    JitterBuffer def;
    assert(def.targetFill() == 24);
  }

  // In-order: pop waits until primed with targetFill packets.
  {
    JitterBuffer jb(4);
    assert(!jb.primed());
    assert(jb.buffered() == 0);
    expectWaiting(jb, 0);  // nothing pushed yet
    assert(pushPkt(jb, 100));
    assert(pushPkt(jb, 101));
    assert(pushPkt(jb, 102));
    assert(!jb.primed());
    assert(jb.buffered() == 3);
    expectWaiting(jb, 100);
    assert(pushPkt(jb, 103));
    assert(jb.primed());
    assert(jb.buffered() == 4);
    expectReady(jb, 100);
    assert(jb.buffered() == 3);
    expectReady(jb, 101);
    expectReady(jb, 102);
    expectReady(jb, 103);
    assert(jb.buffered() == 0);
    expectWaiting(jb, 104);
  }

  // Out-of-order arrival is delivered in sequence order.
  {
    JitterBuffer jb(4);
    assert(pushPkt(jb, 200));
    assert(pushPkt(jb, 202));
    assert(pushPkt(jb, 201));
    assert(pushPkt(jb, 203));
    expectReady(jb, 200);
    expectReady(jb, 201);
    expectReady(jb, 202);
    expectReady(jb, 203);
  }

  // Wraparound 0xFFFF to 0x0000, in order.
  {
    JitterBuffer jb(4);
    assert(pushPkt(jb, 65534));
    assert(pushPkt(jb, 65535));
    assert(pushPkt(jb, 0));
    assert(pushPkt(jb, 1));
    expectReady(jb, 65534);
    expectReady(jb, 65535);
    expectReady(jb, 0);
    expectReady(jb, 1);
  }

  // Wraparound with a hole filled late across the wrap.
  {
    JitterBuffer jb(3);
    assert(pushPkt(jb, 65535));
    assert(pushPkt(jb, 1));
    assert(pushPkt(jb, 0));
    assert(jb.primed());
    expectReady(jb, 65535);
    expectReady(jb, 0);
    expectReady(jb, 1);
    // A replay of an already played sequence is too old now.
    assert(!pushPkt(jb, 65535));
  }

  // Duplicates, too-old packets and oversized payloads are ignored.
  {
    JitterBuffer jb(4);
    assert(pushPkt(jb, 10));
    assert(!pushPkt(jb, 10));
    assert(jb.buffered() == 1);
    assert(pushPkt(jb, 11));
    assert(!pushPkt(jb, 11));
    assert(jb.buffered() == 2);

    std::vector<uint8_t> big(JitterBuffer::kMaxPayload + 1, 0x55);
    assert(!jb.push(12, 0, big.data(), big.size()));
    assert(!jb.push(12, 0, nullptr, 3));
    assert(jb.buffered() == 2);

    assert(pushPkt(jb, 12));
    assert(pushPkt(jb, 13));
    expectReady(jb, 10);
    assert(!pushPkt(jb, 10));  // already popped: behind the read cursor
    assert(!pushPkt(jb, 11));  // duplicate of a still buffered packet
    expectReady(jb, 11);
    expectReady(jb, 12);
    expectReady(jb, 13);
  }

  // Gap resend ranges: reported only when jumping past the highest
  // sequence, and cleared on every push.
  {
    JitterBuffer jb(8);
    std::vector<ResendRange> missing;
    assert(pushPkt(jb, 1000, &missing));
    assert(missing.empty());

    assert(pushPkt(jb, 1003, &missing));
    assert(missing.size() == 1);
    assert(missing[0].firstSeq == 1001);
    assert(missing[0].count == 2);

    assert(pushPkt(jb, 1005, &missing));
    assert(missing.size() == 1);
    assert(missing[0].firstSeq == 1004);
    assert(missing[0].count == 1);

    // Hole fill: accepted, no new range reported.
    assert(pushPkt(jb, 1004, &missing));
    assert(missing.empty());
    assert(pushPkt(jb, 1001, &missing));
    assert(missing.empty());
    assert(pushPkt(jb, 1002, &missing));
    assert(missing.empty());
    assert(pushPkt(jb, 1006, &missing));
    assert(missing.empty());
    assert(jb.buffered() == 7);
  }

  // A hole at the read cursor waits while the span ahead is short, then
  // a late arrival fills it.
  {
    JitterBuffer jb(4);
    assert(pushPkt(jb, 30));
    assert(pushPkt(jb, 32));
    assert(pushPkt(jb, 33));
    assert(pushPkt(jb, 34));
    expectReady(jb, 30);
    expectWaiting(jb, 31);  // span 31..34 is 4, below 2 * targetFill
    expectWaiting(jb, 31);  // waiting does not advance the cursor
    assert(pushPkt(jb, 31));
    expectReady(jb, 31);
    expectReady(jb, 32);
  }

  // Loss advance: once the span ahead reaches twice targetFill, pop
  // reports Lost for the hole and steps over it.
  {
    JitterBuffer jb(3);
    assert(pushPkt(jb, 10));
    assert(pushPkt(jb, 12));
    assert(pushPkt(jb, 13));
    assert(pushPkt(jb, 14));
    assert(pushPkt(jb, 15));
    assert(pushPkt(jb, 16));
    expectReady(jb, 10);
    const auto lost = jb.pop();
    assert(lost.status == PopStatus::Lost);
    assert(lost.seq == 11);
    assert(lost.data.empty());
    assert(jb.nextSeq() == 12);
    expectReady(jb, 12);
    expectReady(jb, 13);
  }

  // FLUSH: packets older than the flush sequence are dropped and the
  // read cursor advances; survivors are kept and priming re-evaluates.
  {
    JitterBuffer jb(4);
    assert(pushPkt(jb, 40));
    assert(pushPkt(jb, 41));
    assert(pushPkt(jb, 42));
    assert(pushPkt(jb, 43));
    assert(jb.buffered() == 4);
    jb.flush(42);
    assert(jb.buffered() == 2);
    assert(jb.nextSeq() == 42);
    assert(!jb.primed());
    expectWaiting(jb, 42);
    assert(pushPkt(jb, 44));
    assert(pushPkt(jb, 45));
    assert(jb.primed());
    expectReady(jb, 42);
    expectReady(jb, 43);
    expectReady(jb, 44);
    expectReady(jb, 45);
  }

  // FLUSH behind the read cursor never moves it backwards, and a flush
  // past everything buffered empties the buffer cleanly.
  {
    JitterBuffer jb(4);
    assert(pushPkt(jb, 50));
    assert(pushPkt(jb, 51));
    assert(pushPkt(jb, 52));
    assert(pushPkt(jb, 53));
    jb.flush(52);
    jb.flush(51);
    assert(jb.nextSeq() == 52);
    assert(pushPkt(jb, 54));
    assert(pushPkt(jb, 55));
    expectReady(jb, 52);

    jb.flush(70);
    assert(jb.buffered() == 0);
    assert(!jb.primed());
    assert(jb.nextSeq() == 70);
    std::vector<ResendRange> missing;
    assert(pushPkt(jb, 70, &missing));
    assert(missing.empty());  // no resend range spanning the flush
    assert(pushPkt(jb, 71));
    assert(pushPkt(jb, 72));
    assert(pushPkt(jb, 73));
    expectReady(jb, 70);
    expectReady(jb, 71);
  }

  // A packet at the 16 KiB limit (matching the ALAC decoder's per-packet
  // cap) is accepted; one byte more is still rejected.
  {
    static_assert(JitterBuffer::kMaxPayload == std::size_t{16384}, "matches alac.cpp");
    JitterBuffer jb(2);
    std::vector<uint8_t> maxPkt(JitterBuffer::kMaxPayload, 0x5A);
    assert(jb.push(400, 7, maxPkt.data(), maxPkt.size()));
    assert(jb.buffered() == 1);
    std::vector<uint8_t> tooBig(JitterBuffer::kMaxPayload + 1, 0x5A);
    assert(!jb.push(401, 7, tooBig.data(), tooBig.size()));
    assert(jb.buffered() == 1);
    assert(jb.push(401, 8, maxPkt.data(), maxPkt.size()));
    assert(jb.primed());
    const auto r = jb.pop();
    assert(r.status == PopStatus::Ready);
    assert(r.seq == 400);
    assert(r.timestamp == 7);
    assert(r.data.size() == JitterBuffer::kMaxPayload);
    assert(r.data.front() == 0x5A && r.data.back() == 0x5A);
  }

  // Sequence-jump fuzz: a 20000-sequence jump is rejected outright by the
  // ring window (one slot lookup, no buffering work) and the stream
  // continues normally afterwards.
  {
    JitterBuffer jb(2);
    assert(pushPkt(jb, 1));
    assert(!pushPkt(jb, static_cast<uint16_t>(1 + 20000)));
    assert(jb.buffered() == 1);
    assert(pushPkt(jb, 2));
    assert(jb.primed());
    expectReady(jb, 1);
    expectReady(jb, 2);
  }

  // reset() returns to the unprimed, empty state.
  {
    JitterBuffer jb(2);
    assert(pushPkt(jb, 7));
    assert(pushPkt(jb, 8));
    assert(jb.primed());
    jb.reset();
    assert(!jb.primed());
    assert(jb.buffered() == 0);
    assert(!jb.hasNext());
    expectWaiting(jb, 0);
    assert(pushPkt(jb, 900));
    assert(pushPkt(jb, 901));
    expectReady(jb, 900);
    expectReady(jb, 901);
  }

  return 0;
}
