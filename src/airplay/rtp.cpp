// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 ZackBeal
#include "airplay/rtp.hpp"

namespace sr::airplay::rtp {
namespace {

uint16_t get16(const uint8_t* p) {
  return static_cast<uint16_t>((static_cast<uint16_t>(p[0]) << 8) | p[1]);
}

uint32_t get32(const uint8_t* p) {
  return (static_cast<uint32_t>(p[0]) << 24) | (static_cast<uint32_t>(p[1]) << 16) |
         (static_cast<uint32_t>(p[2]) << 8) | static_cast<uint32_t>(p[3]);
}

}  // namespace

std::optional<Packet> parse(const uint8_t* data, size_t size) {
  if (data == nullptr || size < 12) return std::nullopt;

  Packet pkt;
  RtpHeader& h = pkt.header;
  const uint8_t b0 = data[0];
  const uint8_t b1 = data[1];
  h.version = static_cast<uint8_t>(b0 >> 6);
  if (h.version != 2) return std::nullopt;
  h.padding = (b0 & 0x20) != 0;
  h.extension = (b0 & 0x10) != 0;
  h.csrcCount = static_cast<uint8_t>(b0 & 0x0F);
  h.marker = (b1 & 0x80) != 0;
  h.payloadType = static_cast<uint8_t>(b1 & 0x7F);
  h.sequence = get16(data + 2);
  h.timestamp = get32(data + 4);
  h.ssrc = get32(data + 8);

  // Fixed header + CSRC list.
  size_t headerLen = 12 + 4 * static_cast<size_t>(h.csrcCount);
  if (size < headerLen) return std::nullopt;

  // Optional extension header: 2-byte id + 2-byte length (32-bit words).
  if (h.extension) {
    if (size < headerLen + 4) return std::nullopt;
    const uint16_t extWords = get16(data + headerLen + 2);
    headerLen += 4 + 4 * static_cast<size_t>(extWords);
    if (size < headerLen) return std::nullopt;
  }

  pkt.payload = data + headerLen;
  pkt.payloadSize = size - headerLen;

  // Padding: the last payload byte counts the padding bytes, itself included.
  if (h.padding) {
    if (pkt.payloadSize == 0) return std::nullopt;
    const size_t padLen = data[size - 1];
    if (padLen == 0 || padLen > pkt.payloadSize) return std::nullopt;
    pkt.payloadSize -= padLen;
  }

  return pkt;
}

void SequenceTracker::prune() {
  for (auto it = missing_.begin(); it != missing_.end();) {
    const int16_t age = diff(*it, highest);
    // A hole is always behind the high-water mark; a non-negative age means
    // the entry is at least 32768 behind and `diff` wrapped, so it is stale
    // (a jump of > 32767 can produce these). Drop those too, or the set
    // would exceed kWindow after an adversarial jump.
    if (age >= 0 || age < -kWindow) {
      it = missing_.erase(it);
      if (gaps > 0) --gaps;
    } else {
      ++it;
    }
  }
  for (auto it = seen_.begin(); it != seen_.end();) {
    const int16_t age = diff(*it, highest);
    if (age > 0 || age < -kWindow) {
      it = seen_.erase(it);
    } else {
      ++it;
    }
  }
  // Hard cap (PoC): drop whatever is farthest behind the high-water mark.
  while (missing_.size() > kMaxKept) {
    auto oldest = missing_.begin();
    for (auto it = missing_.begin(); it != missing_.end(); ++it) {
      if (diff(*it, highest) < diff(*oldest, highest)) oldest = it;
    }
    missing_.erase(oldest);
    if (gaps > 0) --gaps;
  }
  while (seen_.size() > kMaxKept) {
    auto oldest = seen_.begin();
    for (auto it = seen_.begin(); it != seen_.end(); ++it) {
      if (diff(*it, highest) < diff(*oldest, highest)) oldest = it;
    }
    seen_.erase(oldest);
  }
}

void SequenceTracker::push(uint16_t seq) {
  if (!haveFirst) {
    haveFirst = true;
    highest = seq;
    ordered = 1;
    seen_.insert(seq);
    return;
  }

  const int16_t d = diff(seq, highest);
  if (d > 0) {
    // New highest sequence: everything strictly between is missing for now.
    if (d > 1) {
      // Bound the hole fill (DoS): a crafted sequence jump must never
      // insert more than kWindow holes (the O(n) prune() would otherwise
      // be fed up to 32766 entries per packet). Holes farther than
      // kWindow behind the new high-water mark would be dropped by the
      // prune() below anyway, so insert only the newest kWindow ones;
      // the post-prune set and `gaps` are identical to the unbounded fill.
      const int32_t holes = static_cast<int32_t>(d) - 1;
      const int32_t kept = holes > kWindow ? kWindow : holes;
      for (int32_t i = holes - kept + 1; i <= holes; ++i) {
        missing_.insert(static_cast<uint16_t>(highest + i));
      }
      gaps += static_cast<uint32_t>(kept);
    }
    ++ordered;
    highest = seq;
    seen_.insert(seq);
    prune();
    return;
  }
  if (d == 0) {
    ++duplicates;
    return;
  }

  // Older than the high-water mark: a hole fill, a duplicate, or a stray.
  const auto it = missing_.find(seq);
  if (it != missing_.end()) {
    missing_.erase(it);
    if (gaps > 0) --gaps;
    ++outOfOrder;
    seen_.insert(seq);
    return;
  }
  if (seen_.find(seq) != seen_.end()) {
    ++duplicates;
    return;
  }
  ++outOfOrder;
  seen_.insert(seq);
  prune();
}

}  // namespace sr::airplay::rtp
