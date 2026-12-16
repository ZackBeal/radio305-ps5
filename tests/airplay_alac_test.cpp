// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 ZackBeal
// airplay alac: verbatim ALAC packet decoding, bad input rejection, and
// the big-endian L16 fallback conversion.
#undef NDEBUG
#include <cassert>

#include <cstdint>
#include <utility>
#include <vector>

#include "airplay/alac.hpp"

namespace {

using sr::airplay::AlacDecoder;
using sr::airplay::AlacParams;
using sr::airplay::decodeL16Packet;

// MSB-first bit writer for hand-building ALAC packets.
class BitWriter {
 public:
  void write(uint32_t value, uint32_t numBits) {
    for (int i = static_cast<int>(numBits) - 1; i >= 0; --i) {
      if (bitPos_ % 8 == 0) bytes_.push_back(0);
      if (((value >> i) & 1u) != 0) {
        bytes_.back() = static_cast<uint8_t>(
            bytes_.back() | (1u << (7 - (bitPos_ % 8))));
      }
      ++bitPos_;
    }
  }

  const std::vector<uint8_t>& bytes() const { return bytes_; }

 private:
  std::vector<uint8_t> bytes_;
  uint32_t bitPos_ = 0;
};

AlacParams validParams() {
  AlacParams params;
  params.frameLength = 352;
  params.compatVersion = 0;
  params.bitDepth = 16;
  params.pb = 40;
  params.mb = 10;
  params.kb = 14;
  params.channels = 2;
  params.maxRun = 255;
  params.maxFrameBytes = 0;
  params.avgBitRate = 0;
  params.sampleRate = 44100;
  params.valid = true;
  return params;
}

// Verbatim (escape) channel pair element: ID_CPE, instance 0, the
// 12 unused header bits, hasSize=1 with unused shift bits 0 and
// escapeFlag=1, a 32-bit sample count, big-endian 16-bit samples,
// then ID_END.
std::vector<uint8_t> makeVerbatimCpe(
    const std::vector<std::pair<int16_t, int16_t>>& frames,
    uint32_t unusedBits, uint32_t declaredSamples) {
  BitWriter writer;
  writer.write(1, 3);  // ID_CPE
  writer.write(0, 4);  // element instance tag
  writer.write(unusedBits, 12);
  writer.write(0x9, 4);  // hasSize=1, bytesShifted=0, escapeFlag=1
  writer.write(declaredSamples, 32);
  for (const auto& frame : frames) {
    writer.write(static_cast<uint16_t>(frame.first), 16);
    writer.write(static_cast<uint16_t>(frame.second), 16);
  }
  writer.write(7, 3);  // ID_END
  return writer.bytes();
}

// Verbatim single channel element, same layout with ID_SCE and one
// sample stream.
std::vector<uint8_t> makeVerbatimSce(const std::vector<int16_t>& samples) {
  BitWriter writer;
  writer.write(0, 3);  // ID_SCE
  writer.write(0, 4);  // element instance tag
  writer.write(0, 12);
  writer.write(0x9, 4);  // hasSize=1, bytesShifted=0, escapeFlag=1
  writer.write(static_cast<uint32_t>(samples.size()), 32);
  for (const int16_t sample : samples) {
    writer.write(static_cast<uint16_t>(sample), 16);
  }
  writer.write(7, 3);  // ID_END
  return writer.bytes();
}

// Append one verbatim SCE element to an in-progress packet, with an
// explicit declared count that may differ from the samples provided
// (for malicious/truncated multi-element packets).
void writeVerbatimSce(BitWriter& writer, uint32_t instanceTag,
                      const std::vector<int16_t>& samples,
                      uint32_t declaredSamples) {
  writer.write(0, 3);  // ID_SCE
  writer.write(instanceTag, 4);
  writer.write(0, 12);
  writer.write(0x9, 4);  // hasSize=1, bytesShifted=0, escapeFlag=1
  writer.write(declaredSamples, 32);
  for (const int16_t sample : samples) {
    writer.write(static_cast<uint16_t>(sample), 16);
  }
}

// Append one verbatim CPE element to an in-progress packet.
void writeVerbatimCpe(
    BitWriter& writer, uint32_t instanceTag,
    const std::vector<std::pair<int16_t, int16_t>>& frames,
    uint32_t declaredSamples) {
  writer.write(1, 3);  // ID_CPE
  writer.write(instanceTag, 4);
  writer.write(0, 12);
  writer.write(0x9, 4);  // hasSize=1, bytesShifted=0, escapeFlag=1
  writer.write(declaredSamples, 32);
  for (const auto& frame : frames) {
    writer.write(static_cast<uint16_t>(frame.first), 16);
    writer.write(static_cast<uint16_t>(frame.second), 16);
  }
}

// Append a compressed (escapeFlag=0) SCE header with a partial-frame
// sample count: mixBits/mixRes zero, no mixing coefficients (mode 0,
// pbFactor 1, numU 0). The Golomb payload (if any) is whatever the
// caller writes next.
void writeCompressedSceHeader(BitWriter& writer, uint32_t bytesShifted,
                              uint32_t declaredSamples) {
  writer.write(0, 3);  // ID_SCE
  writer.write(0, 4);  // element instance tag
  writer.write(0, 12);  // unused header bits
  // hasSize=1, bytesShifted as given, escapeFlag=0 (compressed)
  writer.write(0x8u | (bytesShifted << 1), 4);
  writer.write(declaredSamples, 32);  // partial frame sample count
  writer.write(0, 8);                 // mixBits
  writer.write(0, 8);                 // mixRes
  writer.write(0, 8);                 // modeU=0, denShiftU=0
  writer.write(1u << 5, 8);           // pbFactorU=1, numU=0
}

// Append a compressed (escapeFlag=0) SCE packet with explicit
// denShift/numactive and zero predictor coefficients, plus a little
// payload and ID_END. modeU=0, pbFactorU=1.
std::vector<uint8_t> makeCompressedSce(uint32_t declaredSamples,
                                       uint32_t denShift,
                                       uint32_t numActive) {
  BitWriter writer;
  writer.write(0, 3);  // ID_SCE
  writer.write(0, 4);  // element instance tag
  writer.write(0, 12);  // unused header bits
  writer.write(0x8, 4);  // hasSize=1, bytesShifted=0, escapeFlag=0
  writer.write(declaredSamples, 32);  // partial frame sample count
  writer.write(0, 8);                 // mixBits
  writer.write(0, 8);                 // mixRes
  writer.write(denShift & 0xfu, 8);   // modeU=0, denShiftU as given
  writer.write((1u << 5) | (numActive & 0x1fu), 8);  // pbFactorU=1, numU
  for (uint32_t i = 0; i < numActive; ++i) writer.write(0, 16);  // coefsU
  writer.write(0xFFFF, 16);  // would-be Golomb payload
  writer.write(7, 3);        // ID_END
  return writer.bytes();
}

}  // namespace

int main() {
  const std::vector<std::pair<int16_t, int16_t>> frames = {
      {0, 0}, {1, -1}, {1000, -1000},
      {32767, -32768}, {12345, -23456}, {-12345, 23456}};
  const std::vector<uint8_t> packet = makeVerbatimCpe(
      frames, 0, static_cast<uint32_t>(frames.size()));

  // Decoding before init is rejected.
  {
    AlacDecoder decoder;
    assert(!decoder.ready());
    std::vector<int16_t> out;
    assert(!decoder.decodePacket(packet.data(), packet.size(), out));
  }

  // Valid stereo verbatim packet decodes to the exact samples.
  {
    AlacDecoder decoder;
    assert(decoder.init(validParams()));
    assert(decoder.ready());
    assert(decoder.frameLength() == 352);
    assert(decoder.sampleRate() == 44100);
    assert(decoder.channels() == 2);

    std::vector<int16_t> out;
    assert(decoder.decodePacket(packet.data(), packet.size(), out));
    std::vector<int16_t> expected;
    for (const auto& frame : frames) {
      expected.push_back(frame.first);
      expected.push_back(frame.second);
    }
    assert(out == expected);
  }

  // Mono verbatim packet duplicates its samples into both channels.
  {
    AlacParams params = validParams();
    params.channels = 1;
    AlacDecoder decoder;
    assert(decoder.init(params));
    assert(decoder.channels() == 1);

    const std::vector<int16_t> samples = {7, -7, 30000, -30000};
    const std::vector<uint8_t> monoPacket = makeVerbatimSce(samples);
    std::vector<int16_t> out;
    assert(decoder.decodePacket(monoPacket.data(), monoPacket.size(), out));
    const std::vector<int16_t> expected = {7, 7, -7, -7, 30000,
                                           30000, -30000, -30000};
    assert(out == expected);
  }

  // Bad parameters are rejected and leave the decoder not ready.
  {
    const auto badInit = [](const AlacParams& params) {
      AlacDecoder decoder;
      return !decoder.init(params) && !decoder.ready();
    };
    AlacParams params = validParams();
    params.frameLength = 0;
    assert(badInit(params));
    params = validParams();
    params.frameLength = 4097;
    assert(badInit(params));
    params = validParams();
    params.channels = 0;
    assert(badInit(params));
    params = validParams();
    params.channels = 3;
    assert(badInit(params));
    params = validParams();
    params.bitDepth = 8;
    assert(badInit(params));
    params = validParams();
    params.bitDepth = 20;
    assert(badInit(params));
    params = validParams();
    params.sampleRate = 7999;
    assert(badInit(params));
    params = validParams();
    params.sampleRate = 192001;
    assert(badInit(params));
    params = validParams();
    params.compatVersion = 1;
    assert(badInit(params));
    // kb must be in 1..31: ag_dec.c computes (1u << kb), UB for kb >= 32.
    params = validParams();
    params.kb = 32;
    assert(badInit(params));
    params = validParams();
    params.kb = 0;
    assert(badInit(params));

    // Boundary values that must be accepted.
    params = validParams();
    params.frameLength = 1;
    params.sampleRate = 8000;
    params.bitDepth = 24;
    AlacDecoder decoder;
    assert(decoder.init(params));
    params.frameLength = 4096;
    params.sampleRate = 192000;
    assert(decoder.init(params));
    assert(decoder.frameLength() == 4096);
    assert(decoder.sampleRate() == 192000);
  }

  // Empty, null and oversized packets are rejected without a crash.
  {
    AlacDecoder decoder;
    assert(decoder.init(validParams()));
    std::vector<int16_t> out;
    assert(!decoder.decodePacket(packet.data(), 0, out));
    assert(!decoder.decodePacket(nullptr, packet.size(), out));
    const std::vector<uint8_t> oversized(16385, 0);
    assert(!decoder.decodePacket(oversized.data(), oversized.size(), out));
  }

  // Truncated packets are rejected without a crash.
  {
    AlacDecoder decoder;
    assert(decoder.init(validParams()));
    std::vector<int16_t> out;
    assert(!decoder.decodePacket(packet.data(), 3, out));
    const size_t cutShort = 8;  // header plus only part of the samples
    assert(cutShort < packet.size());
    assert(!decoder.decodePacket(packet.data(), cutShort, out));
  }

  // Corrupt packets are rejected without a crash: nonzero unused
  // header bits, a sample count beyond frameLength, and an
  // unsupported element tag (ID_CCE).
  {
    AlacDecoder decoder;
    assert(decoder.init(validParams()));
    std::vector<int16_t> out;

    const std::vector<uint8_t> badUnused =
        makeVerbatimCpe(frames, 1, static_cast<uint32_t>(frames.size()));
    assert(!decoder.decodePacket(badUnused.data(), badUnused.size(), out));

    const std::vector<uint8_t> badCount = makeVerbatimCpe(frames, 0, 4000);
    assert(!decoder.decodePacket(badCount.data(), badCount.size(), out));

    BitWriter writer;
    writer.write(2, 3);  // ID_CCE, unsupported by the decoder
    writer.write(0, 32);
    const std::vector<uint8_t> badTag = writer.bytes();
    assert(!decoder.decodePacket(badTag.data(), badTag.size(), out));

    BitWriter endWriter;
    endWriter.write(7, 3);  // ID_END with no audio element
    endWriter.write(0, 13);
    const std::vector<uint8_t> endOnly = endWriter.bytes();
    assert(!decoder.decodePacket(endOnly.data(), endOnly.size(), out));

    // A leading ID_FIL (tag 6) followed by a crafted verbatim element
    // with an out-of-range sample count is rejected before decoding.
    BitWriter filWriter;
    filWriter.write(6, 3);  // ID_FIL
    filWriter.write(1, 3);  // crafted second element: ID_CPE
    filWriter.write(0, 4);  // element instance tag
    filWriter.write(0, 12);  // unused header bits
    filWriter.write(0x9, 4);  // hasSize=1, bytesShifted=0, escapeFlag=1
    filWriter.write(4000, 32);  // declared samples beyond frameLength
    for (const auto& frame : frames) {
      filWriter.write(static_cast<uint16_t>(frame.first), 16);
      filWriter.write(static_cast<uint16_t>(frame.second), 16);
    }
    filWriter.write(7, 3);  // ID_END
    const std::vector<uint8_t> filPacket = filWriter.bytes();
    assert(!decoder.decodePacket(filPacket.data(), filPacket.size(), out));
  }

  // Multi-element packets: a valid first SCE (1 sample) followed by a
  // malicious second element is cleanly rejected, without a crash, while
  // a well-formed SCE+SCE stereo packet still decodes.
  {
    AlacDecoder decoder;
    assert(decoder.init(validParams()));  // stereo, frameLength 352
    std::vector<int16_t> out;

    // Positive control: SCE{11} + SCE{-22} fills both channels.
    {
      BitWriter writer;
      writeVerbatimSce(writer, 0, {11}, 1);
      writeVerbatimSce(writer, 1, {-22}, 1);
      writer.write(7, 3);  // ID_END
      const std::vector<uint8_t> twoSce = writer.bytes();
      assert(decoder.decodePacket(twoSce.data(), twoSce.size(), out));
      const std::vector<int16_t> expected = {11, -22};
      assert(out == expected);
    }

    // (a) Second SCE declares 4000 samples: beyond frameLength (352) and
    // the caller buffer, though only two samples follow.
    {
      BitWriter writer;
      writeVerbatimSce(writer, 0, {42}, 1);
      writeVerbatimSce(writer, 1, {1, 2}, 4000);
      writer.write(7, 3);  // ID_END
      const std::vector<uint8_t> malicious = writer.bytes();
      assert(!decoder.decodePacket(malicious.data(), malicious.size(), out));
    }

    // (a) Second element is a CPE: 1 + 2 channels exceeds the stereo
    // channel count, even though its sample count is in range.
    {
      BitWriter writer;
      writeVerbatimSce(writer, 0, {42}, 1);
      writeVerbatimCpe(writer, 1, {{1, 2}}, 1);
      writer.write(7, 3);  // ID_END
      const std::vector<uint8_t> malicious = writer.bytes();
      assert(!decoder.decodePacket(malicious.data(), malicious.size(), out));
    }

    // (b) Truncated multi-element verbatim packet: the second SCE
    // declares 10 samples but only two follow (plus ID_END).
    {
      BitWriter writer;
      writeVerbatimSce(writer, 0, {42}, 1);
      writeVerbatimSce(writer, 1, {3, 4}, 10);
      writer.write(7, 3);  // ID_END
      const std::vector<uint8_t> truncated = writer.bytes();
      assert(!decoder.decodePacket(truncated.data(), truncated.size(), out));
    }

    // The decoder still works after rejecting those packets.
    assert(decoder.decodePacket(packet.data(), packet.size(), out));
    assert(out.size() == frames.size() * 2);
  }

  // Compressed-mode (escapeFlag=0) packets: truncated headers and
  // Golomb payloads, and a zero channel bit width, are cleanly rejected
  // (the bounded bit reader latches its overrun sentinel / dyn_decomp
  // runs out of packet bits, never an out-of-bounds read).
  {
    AlacParams params = validParams();
    params.channels = 1;
    AlacDecoder decoder;
    assert(decoder.init(params));
    std::vector<int16_t> out;

    // (a) Mid-header truncation: the packet ends inside the compressed
    // header, right after mixBits (the mixRes read overruns).
    {
      BitWriter writer;
      writer.write(0, 3);  // ID_SCE
      writer.write(0, 4);  // element instance tag
      writer.write(0, 12);  // unused header bits
      writer.write(0x8, 4);  // hasSize=1, bytesShifted=0, escapeFlag=0
      writer.write(8, 32);   // partial frame sample count
      writer.write(0, 8);    // mixBits -- then the packet ends
      const std::vector<uint8_t> truncated = writer.bytes();
      assert(!decoder.decodePacket(truncated.data(), truncated.size(), out));
    }

    // (a) Mid-Golomb truncation: a complete compressed header declaring
    // 200 samples, but only two payload bytes follow before the packet
    // ends, so the run out of bits part-way through the payload.
    {
      BitWriter writer;
      writeCompressedSceHeader(writer, 0, 200);
      writer.write(0xFFFF, 16);  // far too little Golomb data for 200 samples
      const std::vector<uint8_t> truncated = writer.bytes();
      assert(!decoder.decodePacket(truncated.data(), truncated.size(), out));
    }

    // (b) bytesShifted=2 on 16-bit gives chanBits == 0: enough shifted
    // bytes are present for the skip check to pass, so the rejection
    // must come from the chanBits check before dyn_decomp. Declared
    // 4 samples need 4*16=64 shifted bits, provided here.
    {
      BitWriter writer;
      writeCompressedSceHeader(writer, 2, 4);
      writer.write(0, 32);       // shifted-off bytes for the 4 samples
      writer.write(0, 32);       // (BitWriter writes at most 32 bits at once)
      writer.write(0xFFFF, 16);  // would-be Golomb payload
      writer.write(7, 3);        // ID_END
      const std::vector<uint8_t> badChanBits = writer.bytes();
      assert(!decoder.decodePacket(badChanBits.data(), badChanBits.size(), out));
    }

    // (c) denShiftU == 0 with numactive 4: dp_dec.c's (1 << (denshift - 1))
    // would be UB, so the packet is cleanly rejected before decoding.
    // Declared 8 samples so only the denShift guard can reject it.
    {
      const std::vector<uint8_t> badDenShift = makeCompressedSce(8, 0, 4);
      assert(!decoder.decodePacket(badDenShift.data(), badDenShift.size(),
                                   out));
    }

    // (d) Small declared frame (2 samples) with numactive 10: unpc_block
    // would write past the 2-sample predictor buffer, so the packet is
    // cleanly rejected. denShift is valid, so only the numactive guard
    // can reject it.
    {
      const std::vector<uint8_t> badNumActive = makeCompressedSce(2, 9, 10);
      assert(!decoder.decodePacket(badNumActive.data(),
                                   badNumActive.size(), out));
    }

    // The decoder still works after rejecting those packets.
    const std::vector<int16_t> samples = {5, -5};
    const std::vector<uint8_t> monoPacket = makeVerbatimSce(samples);
    assert(decoder.decodePacket(monoPacket.data(), monoPacket.size(), out));
  }

  // Compressed CPE with mixBits=32 and mixRes=1: unmix would shift a
  // 32-bit value by 32 bits (UB), so the packet is cleanly rejected
  // before decoding. The rest of the header is well formed (numU/numV
  // 0), so only the mixBits guard can reject it.
  {
    AlacDecoder decoder;
    assert(decoder.init(validParams()));  // stereo
    std::vector<int16_t> out;

    BitWriter writer;
    writer.write(1, 3);    // ID_CPE
    writer.write(0, 4);    // element instance tag
    writer.write(0, 12);   // unused header bits
    writer.write(0x8, 4);  // hasSize=1, bytesShifted=0, escapeFlag=0
    writer.write(4, 32);   // partial frame sample count
    writer.write(32, 8);   // mixBits = 32
    writer.write(1, 8);    // mixRes = 1
    writer.write(0, 8);    // modeU=0, denShiftU=0 (numU=0, so exempt)
    writer.write(1u << 5, 8);   // pbFactorU=1, numU=0
    writer.write(0, 8);         // modeV=0, denShiftV=0 (numV=0, so exempt)
    writer.write(1u << 5, 8);   // pbFactorV=1, numV=0
    writer.write(0xFFFF, 16);   // would-be Golomb payload
    writer.write(7, 3);         // ID_END
    const std::vector<uint8_t> badMixBits = writer.bytes();
    assert(!decoder.decodePacket(badMixBits.data(), badMixBits.size(), out));

    // The decoder still works after rejecting the packet.
    assert(decoder.decodePacket(packet.data(), packet.size(), out));
  }

  // Single-channel vs channel-pair match: a CPE packet fed to a mono
  // decoder is rejected.
  {
    AlacParams params = validParams();
    params.channels = 1;
    AlacDecoder decoder;
    assert(decoder.init(params));
    std::vector<int16_t> out;
    assert(!decoder.decodePacket(packet.data(), packet.size(), out));
  }

  // reset() returns to the uninitialised state and init() works again.
  {
    AlacDecoder decoder;
    assert(decoder.init(validParams()));
    std::vector<int16_t> out;
    assert(decoder.decodePacket(packet.data(), packet.size(), out));

    decoder.reset();
    assert(!decoder.ready());
    assert(decoder.frameLength() == 0);
    assert(decoder.sampleRate() == 0);
    assert(decoder.channels() == 0);
    assert(!decoder.decodePacket(packet.data(), packet.size(), out));

    assert(decoder.init(validParams()));
    assert(decoder.decodePacket(packet.data(), packet.size(), out));
    assert(out.size() == frames.size() * 2);
  }

  // L16 stereo: big-endian samples pass through in order.
  {
    const std::vector<uint8_t> pcm = {0x00, 0x64, 0xFF, 0x9C, 0x7F,
                                      0xFF, 0x80, 0x00};
    std::vector<int16_t> out;
    assert(decodeL16Packet(pcm.data(), pcm.size(), 2, out));
    const std::vector<int16_t> expected = {100, -100, 32767, -32768};
    assert(out == expected);
  }

  // L16 mono: each sample is duplicated into both channels.
  {
    const std::vector<uint8_t> pcm = {0x00, 0x2A, 0xFF, 0xD6};
    std::vector<int16_t> out;
    assert(decodeL16Packet(pcm.data(), pcm.size(), 1, out));
    const std::vector<int16_t> expected = {42, 42, -42, -42};
    assert(out == expected);
  }

  // L16 rejects bad channel counts, ragged lengths and empty input,
  // leaving the output untouched.
  {
    const std::vector<uint8_t> pcm = {0x00, 0x01, 0x00, 0x02};
    std::vector<int16_t> out = {9, 9};
    assert(!decodeL16Packet(pcm.data(), pcm.size(), 0, out));
    assert(!decodeL16Packet(pcm.data(), pcm.size(), 3, out));
    assert(!decodeL16Packet(pcm.data(), 3, 2, out));
    assert(!decodeL16Packet(pcm.data(), 3, 1, out));
    assert(!decodeL16Packet(pcm.data(), 0, 2, out));
    assert(!decodeL16Packet(nullptr, pcm.size(), 2, out));
    const std::vector<int16_t> expected = {9, 9};
    assert(out == expected);
  }

  return 0;
}
