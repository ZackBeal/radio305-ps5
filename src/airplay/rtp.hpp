// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 ZackBeal
#pragma once
// AirPlay 1 ("classic") RTP audio depayloader: parses raw RTP packets and
// extracts the (still encrypted) ALAC payload. Pure bytes in/out; the caller
// owns the sockets (UDP or TCP) and the AES-128-CBC decryption (the payload
// IV resets at the start of each packet; the session key comes from the
// RSA-OAEP exchange, which is out of scope here).
#include <cstddef>
#include <cstdint>
#include <optional>
#include <unordered_set>

namespace sr::airplay::rtp {

struct RtpHeader {
  uint8_t version = 0;
  bool padding = false;
  bool extension = false;
  uint8_t csrcCount = 0;
  bool marker = false;
  uint8_t payloadType = 0;
  uint16_t sequence = 0;
  uint32_t timestamp = 0;  // in samples at the stream rate (44.1 kHz for classic AirPlay)
  uint32_t ssrc = 0;
};

struct Packet {
  RtpHeader header;
  const uint8_t* payload = nullptr;  // points into the caller's buffer, not owned
  size_t payloadSize = 0;
};

// Parse a raw RTP packet. Returns nullopt on malformed input: too short
// (<12 bytes), wrong version, csrcCount larger than the packet can hold,
// or an extension header that doesn't fit.
std::optional<Packet> parse(const uint8_t* data, size_t size);

// Sequence gap tracker: given incoming packets in receive order, reports
// lost/out-of-order/duplicate counts and the current high-water-mark
// sequence number. `gaps` is the number of sequence numbers currently
// believed missing (a late packet that fills a hole decrements it).
class SequenceTracker {
 public:
  void push(uint16_t seq);
  uint32_t ordered = 0;      // delivered in sequence (new highest seq)
  uint32_t duplicates = 0;   // seq already seen
  uint32_t outOfOrder = 0;   // arrived with seq < highest
  uint32_t gaps = 0;         // missing sequence numbers currently outstanding
  bool haveFirst = false;
  uint16_t highest = 0;

  // Active-gap window: prune() drops holes more than this far behind
  // `highest`, so `missing_` can never hold more than kWindow entries.
  static constexpr int32_t kWindow = 2048;  // keep this far behind highest

  // Current size of the active-gap set (test/diagnostic accessor).
  size_t missingCount() const { return missing_.size(); }

 private:
  // 16-bit wraparound: use the "half the space" rule to tell "newer" from
  // "older" when they're numerically close.
  static int16_t diff(uint16_t a, uint16_t b) {
    return static_cast<int16_t>(static_cast<uint16_t>(a - b));
  }

  // Drop missing/seen entries far behind `highest` (and enforce the cap).
  void prune();

  static constexpr size_t kMaxKept = 4096;     // hard cap per set (PoC)
  std::unordered_set<uint16_t> missing_;       // holes below highest, not yet filled
  std::unordered_set<uint16_t> seen_;          // seqs delivered (for duplicates)
};

}  // namespace sr::airplay::rtp
