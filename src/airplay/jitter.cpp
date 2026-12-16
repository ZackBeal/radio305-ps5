// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 ZackBeal
#include "airplay/jitter.hpp"

namespace sr::airplay {

JitterBuffer::JitterBuffer(size_t targetFill) : targetFill_(targetFill) {
  if (targetFill_ < 1) targetFill_ = 1;
  if (targetFill_ > kCapacity / 2) targetFill_ = kCapacity / 2;
}

void JitterBuffer::reset() {
  for (Slot& slot : slots_) {
    slot.occupied = false;
    slot.seq = 0;
    slot.timestamp = 0;
    slot.data.clear();
  }
  buffered_ = 0;
  primed_ = false;
  haveNext_ = false;
  haveHighest_ = false;
  nextSeq_ = 0;
  highest_ = 0;
}

void JitterBuffer::updatePrimed() {
  if (primed_ || !haveNext_ || !haveHighest_) return;
  const int32_t span = static_cast<int32_t>(seqDiff(highest_, nextSeq_)) + 1;
  if ((span > 0 && static_cast<size_t>(span) >= targetFill_) ||
      buffered_ >= targetFill_) {
    primed_ = true;
  }
}

void JitterBuffer::flush(uint16_t nextSeq) {
  for (Slot& slot : slots_) {
    if (slot.occupied && seqDiff(slot.seq, nextSeq) < 0) {
      slot.occupied = false;
      slot.data.clear();
      if (buffered_ > 0) --buffered_;
    }
  }
  if (!haveNext_) {
    haveNext_ = true;
    nextSeq_ = nextSeq;
  } else if (seqDiff(nextSeq, nextSeq_) > 0) {
    nextSeq_ = nextSeq;
  }
  if (haveHighest_ && seqDiff(highest_, nextSeq_) < 0) haveHighest_ = false;
  // Re-prime from whatever survived the flush.
  primed_ = false;
  updatePrimed();
}

bool JitterBuffer::push(uint16_t seq, uint32_t ts, const uint8_t* data,
                        size_t len, std::vector<ResendRange>* missingOut) {
  if (missingOut != nullptr) missingOut->clear();
  if (len > kMaxPayload) return false;
  if (len > 0 && data == nullptr) return false;

  if (!haveNext_) {
    Slot& slot = slots_[indexFor(seq)];
    slot.occupied = false;
    slot.seq = seq;
    slot.timestamp = ts;
    slot.data.clear();
    if (len > 0) slot.data.assign(data, data + len);
    slot.occupied = true;
    ++buffered_;
    nextSeq_ = seq;
    highest_ = seq;
    haveNext_ = true;
    haveHighest_ = true;
    updatePrimed();
    return true;
  }

  const int32_t diffNext = seqDiff(seq, nextSeq_);
  if (diffNext < 0) return false;  // behind the read cursor: already played or flushed
  if (diffNext >= static_cast<int32_t>(kCapacity)) return false;  // outside the ring window

  Slot& slot = slots_[indexFor(seq)];
  if (slot.occupied) return false;  // duplicate, or a foreign packet in this ring slot

  const int32_t diffHighest = haveHighest_ ? seqDiff(seq, highest_) : 0;
  if (missingOut != nullptr) {
    if (!haveHighest_) {
      if (diffNext > 0) {
        missingOut->push_back(
            ResendRange{nextSeq_, static_cast<uint16_t>(diffNext)});
      }
    } else if (diffHighest > 1) {
      missingOut->push_back(ResendRange{
          static_cast<uint16_t>(highest_ + 1),
          static_cast<uint16_t>(diffHighest - 1)});
    }
  }

  slot.seq = seq;
  slot.timestamp = ts;
  slot.data.clear();
  if (len > 0) slot.data.assign(data, data + len);
  slot.occupied = true;
  ++buffered_;

  if (!haveHighest_ || diffHighest > 0) {
    highest_ = seq;
    haveHighest_ = true;
  }
  updatePrimed();
  return true;
}

PopResult JitterBuffer::pop() {
  PopResult result;
  result.seq = nextSeq_;
  if (!haveNext_ || !primed_) return result;

  Slot& slot = slots_[indexFor(nextSeq_)];
  if (slot.occupied && slot.seq == nextSeq_) {
    result.status = PopStatus::Ready;
    result.seq = slot.seq;
    result.timestamp = slot.timestamp;
    result.data = slot.data;
    slot.occupied = false;
    slot.data.clear();
    if (buffered_ > 0) --buffered_;
    nextSeq_ = static_cast<uint16_t>(nextSeq_ + 1);
    return result;
  }

  // Hole at the read cursor: declare it lost only once enough packets
  // are buffered ahead of it, otherwise wait for a late arrival.
  int32_t span = 0;
  if (haveHighest_) {
    const int32_t lead = seqDiff(highest_, nextSeq_);
    if (lead >= 0) span = lead + 1;
  }
  size_t threshold = targetFill_ * 2;
  if (threshold > kMaxLead) threshold = kMaxLead;
  if (threshold == 0) threshold = 1;
  if (span > 0 && static_cast<size_t>(span) >= threshold) {
    result.status = PopStatus::Lost;
    nextSeq_ = static_cast<uint16_t>(nextSeq_ + 1);
    return result;
  }
  return result;
}

}  // namespace sr::airplay
