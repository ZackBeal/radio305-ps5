// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 ZackBeal
#pragma once
// RAOP RTP jitter buffer: a fixed ring of decoded audio packets keyed by
// their 16-bit RTP sequence number. Pure in-memory; the caller owns the
// sockets, decryption, resend requests and any silence it emits for a
// lost packet. Sequence comparisons use the mod-65536 half-range rule, so
// streams crossing 0xFFFF to 0x0000 are handled.
#include <array>
#include <cstddef>
#include <cstdint>
#include <vector>

namespace sr::airplay {

struct ResendRange {
  uint16_t firstSeq = 0;
  uint16_t count = 0;
};

enum class PopStatus { Waiting, Ready, Lost };

struct PopResult {
  PopStatus status = PopStatus::Waiting;
  uint16_t seq = 0;
  uint32_t timestamp = 0;  // valid when status is Ready
  std::vector<uint8_t> data;  // valid when status is Ready
};

class JitterBuffer {
 public:
  static constexpr size_t kCapacity = 128;
  // Matches the ALAC decoder's per-packet limit (alac.cpp).
  static constexpr size_t kMaxPayload = 16384;
  // Upper bound on the buffered span (from the next expected sequence to
  // the highest seen) that pop() will wait over before declaring a loss.
  static constexpr size_t kMaxLead = kCapacity / 2;

  // targetFill is clamped to [1, kCapacity / 2].
  explicit JitterBuffer(size_t targetFill = 24);

  void reset();
  // Discard packets older than nextSeq (mod 65536) and advance the read
  // cursor to nextSeq if it is behind it. Never moves the cursor back.
  void flush(uint16_t nextSeq);

  // Insert one packet. Returns false (packet ignored) for oversized
  // payloads, packets behind the read cursor, far-future packets outside
  // the ring window, and duplicates. When the packet jumps past the
  // previous highest sequence, the hole behind it is reported in
  // missingOut (cleared first) as a single ResendRange.
  bool push(uint16_t seq, uint32_t ts, const uint8_t* data, size_t len,
            std::vector<ResendRange>* missingOut = nullptr);

  // Waiting until primed (buffered span or packet count reaches
  // targetFill). Once primed: Ready with the next packet in sequence, or
  // Lost when the next sequence is missing but the span buffered ahead of
  // it reaches twice targetFill (capped at kMaxLead). A Lost result
  // advances the read cursor by one so the caller can emit silence and
  // pop again. pop() never blocks.
  PopResult pop();

  size_t buffered() const { return buffered_; }
  bool primed() const { return primed_; }
  size_t targetFill() const { return targetFill_; }
  uint16_t nextSeq() const { return nextSeq_; }
  bool hasNext() const { return haveNext_; }

 private:
  struct Slot {
    bool occupied = false;
    uint16_t seq = 0;
    uint32_t timestamp = 0;
    std::vector<uint8_t> data;
  };

  // 16-bit wraparound: positive when a is newer than b, negative when older.
  static int16_t seqDiff(uint16_t a, uint16_t b) {
    return static_cast<int16_t>(static_cast<uint16_t>(a - b));
  }

  void updatePrimed();
  static size_t indexFor(uint16_t seq) {
    return static_cast<size_t>(seq) & (kCapacity - 1);
  }

  size_t targetFill_;
  std::array<Slot, kCapacity> slots_{};
  size_t buffered_ = 0;
  bool primed_ = false;
  bool haveNext_ = false;
  bool haveHighest_ = false;
  uint16_t nextSeq_ = 0;
  uint16_t highest_ = 0;
};

}  // namespace sr::airplay
