// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 ZackBeal
#include "airplay/alac.hpp"

#include <array>
#include <cstring>
#include <utility>
#include <vector>

#include "ALACBitUtilities.h"
#include "ALACDecoder.h"

namespace sr::airplay {
namespace {

constexpr size_t kMaxPacketBytes = 16384;
constexpr size_t kGuardBytes = 16;

void putU32Be(uint8_t* dst, uint32_t value) {
  dst[0] = static_cast<uint8_t>((value >> 24) & 0xFFu);
  dst[1] = static_cast<uint8_t>((value >> 16) & 0xFFu);
  dst[2] = static_cast<uint8_t>((value >> 8) & 0xFFu);
  dst[3] = static_cast<uint8_t>(value & 0xFFu);
}

void putU16Be(uint8_t* dst, uint16_t value) {
  dst[0] = static_cast<uint8_t>((value >> 8) & 0xFFu);
  dst[1] = static_cast<uint8_t>(value & 0xFFu);
}

// Minimal bounded MSB-first bit reader, used only to pre-validate the
// first element header before handing the packet to the Apple decoder.
// The decoder now bounds-checks every element; this pre-validation is
// defence in depth for the first element (whose type must also match the
// configured channel count) so a corrupt or truncated packet is rejected
// before any decoding happens.
struct BitReader {
  const uint8_t* data = nullptr;
  size_t len = 0;
  size_t bitPos = 0;

  bool read(uint32_t numBits, uint32_t& out) {
    if (bitPos + numBits > len * 8) return false;
    uint32_t value = 0;
    for (uint32_t i = 0; i < numBits; ++i) {
      const uint32_t bit =
          (data[bitPos / 8] >> (7 - (bitPos % 8))) & 1u;
      value = (value << 1) | bit;
      ++bitPos;
    }
    out = value;
    return true;
  }
};

// Check the header of the first element when it is a single channel
// (tag 0, ID_SCE) or channel pair (tag 1, ID_CPE) element: unused header
// bits zero, no reserved shift value, declared sample count within
// frameLength, and, for verbatim packets, enough payload bytes for every
// declared sample. The element type must also match the configured
// channels: a channel pair needs two channels (ID_CPE is rejected for a
// mono decoder, while ID_SCE may lead a stereo packet whose second
// element fills the other channel). Any other leading tag is rejected
// here: a leading ID_END would otherwise be accepted as an empty frame,
// and a leading fill, DSE or unknown tag could let a crafted second
// verbatim element reach the decoder with a bogus first element. Only
// ID_SCE (0) or ID_CPE (1) may lead a packet. Later elements are bounded
// by the same per-element checks inside the decoder.
bool validateFirstElement(const uint8_t* packet, size_t len,
                          uint32_t frameLength, uint32_t channels,
                          uint32_t bitDepth) {
  BitReader reader{packet, len, 0};
  uint32_t tag = 0;
  if (!reader.read(3, tag)) return false;
  if (tag != 0 && tag != 1) return false;
  if (tag == 1 && channels < 2) return false;  // pair element, mono decoder

  uint32_t scratch = 0;
  if (!reader.read(4, scratch)) return false;  // element instance tag
  if (!reader.read(12, scratch)) return false;
  if (scratch != 0) return false;  // 12 unused header bits must be zero
  if (!reader.read(4, scratch)) return false;
  const uint32_t partialFrame = scratch >> 3;
  const uint32_t bytesShifted = (scratch >> 1) & 0x3u;
  const uint32_t escapeFlag = scratch & 0x1u;
  if (bytesShifted == 3) return false;  // reserved shift value

  uint32_t declared = frameLength;
  if (partialFrame != 0) {
    if (!reader.read(32, declared)) return false;
    if (declared == 0 || declared > frameLength) return false;
  }

  if (escapeFlag != 0) {
    // Verbatim element: samples follow as raw bitDepth-wide values.
    // A channel pair carries two channels per sample; a single channel
    // element carries the bit depth less any shifted-off bytes.
    const uint32_t elementChannels = (tag == 1) ? 2 : 1;
    const uint32_t bitsPerChannel =
        (tag == 1) ? bitDepth : (bitDepth - bytesShifted * 8);
    if (bitsPerChannel == 0) return false;
    const uint64_t requiredBits =
        static_cast<uint64_t>(reader.bitPos) +
        static_cast<uint64_t>(declared) * elementChannels * bitsPerChannel +
        3;  // trailing ID_END tag
    if (requiredBits > static_cast<uint64_t>(len) * 8) return false;
  }
  return true;
}

int16_t int16FromBytes(const uint8_t* src) {
  int16_t value = 0;
  std::memcpy(&value, src, sizeof(value));
  return value;
}

int16_t int16FromBigEndian(const uint8_t* src) {
  const uint16_t bits =
      static_cast<uint16_t>((static_cast<uint16_t>(src[0]) << 8) | src[1]);
  int16_t value = 0;
  std::memcpy(&value, &bits, sizeof(value));
  return value;
}

// Downshift one signed 24-bit little-endian sample (the byte layout the
// Apple decoder produces on little-endian hosts) to int16_t.
int16_t int16From24Le(const uint8_t* src) {
  int32_t value = static_cast<int32_t>(src[0]) |
                  (static_cast<int32_t>(src[1]) << 8) |
                  (static_cast<int32_t>(src[2]) << 16);
  if ((value & 0x800000) != 0) value -= 0x1000000;
  return static_cast<int16_t>(value >> 8);
}

}  // namespace

struct AlacDecoder::Impl {
  ALACDecoder decoder;
  std::vector<uint8_t> scratch;
  std::vector<uint8_t> samples;
};

AlacDecoder::AlacDecoder() {
  reset();
}
AlacDecoder::~AlacDecoder() = default;

bool AlacDecoder::init(const AlacParams& params) {
  reset();

  if (params.frameLength < 1 || params.frameLength > 4096) return false;
  if (params.channels != 1 && params.channels != 2) return false;
  if (params.bitDepth != 16 && params.bitDepth != 24) return false;
  if (params.sampleRate < 8000 || params.sampleRate > 192000) return false;
  // kb in 1..31: ag_dec.c computes (1u << kb), UB for kb >= 32.
  if (params.kb == 0 || params.kb >= 32) return false;

  // Pack the 24-byte big-endian ALACSpecificConfig magic cookie.
  std::array<uint8_t, 24> cookie{};
  putU32Be(cookie.data() + 0, params.frameLength);
  cookie[4] = params.compatVersion;
  cookie[5] = params.bitDepth;
  cookie[6] = params.pb;
  cookie[7] = params.mb;
  cookie[8] = params.kb;
  cookie[9] = params.channels;
  putU16Be(cookie.data() + 10, params.maxRun);
  putU32Be(cookie.data() + 12, params.maxFrameBytes);
  putU32Be(cookie.data() + 16, params.avgBitRate);
  putU32Be(cookie.data() + 20, params.sampleRate);

  auto impl = std::make_unique<Impl>();
  if (impl->decoder.Init(cookie.data(), static_cast<uint32_t>(cookie.size())) !=
      ALAC_noErr) {
    return false;
  }

  impl_ = std::move(impl);
  params_ = params;
  ready_ = true;
  return true;
}

bool AlacDecoder::decodePacket(const uint8_t* packet, size_t len,
                               std::vector<int16_t>& outStereoPcm) {
  if (!ready_ || impl_ == nullptr) return false;
  if (packet == nullptr || len == 0 || len > kMaxPacketBytes) return false;
  if (!validateFirstElement(packet, len, params_.frameLength,
                            params_.channels, params_.bitDepth)) {
    return false;
  }

  // The Apple bit reader always looks a few bytes past the current bit
  // position, so trail the packet copy with zero guard bytes. The bit
  // buffer itself is bounded to the real packet length.
  impl_->scratch.assign(len + kGuardBytes, 0);
  std::memcpy(impl_->scratch.data(), packet, len);

  const uint32_t bytesPerSample =
      (params_.bitDepth == 24) ? 3u : 2u;
  impl_->samples.assign(
      static_cast<size_t>(params_.frameLength) * params_.channels *
          bytesPerSample,
      0);

  BitBuffer bits{};
  BitBufferInit(&bits, impl_->scratch.data(), static_cast<uint32_t>(len));
  uint32_t outSamples = 0;
  const int32_t status = impl_->decoder.Decode(
      &bits, impl_->samples.data(), params_.frameLength, params_.channels,
      &outSamples);
  if (status != ALAC_noErr) return false;
  if (outSamples == 0 || outSamples > params_.frameLength) return false;

  std::vector<int16_t> decoded(static_cast<size_t>(outSamples) * 2);
  for (uint32_t i = 0; i < outSamples; ++i) {
    int16_t channelSamples[2] = {0, 0};
    const uint32_t channelCount = (params_.channels == 1) ? 1 : 2;
    for (uint32_t c = 0; c < channelCount; ++c) {
      const size_t offset =
          (static_cast<size_t>(i) * params_.channels + c) * bytesPerSample;
      channelSamples[c] = (params_.bitDepth == 24)
                              ? int16From24Le(&impl_->samples[offset])
                              : int16FromBytes(&impl_->samples[offset]);
    }
    decoded[static_cast<size_t>(i) * 2] = channelSamples[0];
    decoded[static_cast<size_t>(i) * 2 + 1] =
        (params_.channels == 1) ? channelSamples[0] : channelSamples[1];
  }
  outStereoPcm = std::move(decoded);
  return true;
}

void AlacDecoder::reset() {
  impl_.reset();
  // AlacParams{} carries SDP defaults (352 / 44100 / 2), not zeros, so
  // zero every field explicitly: getters must report 0 when not ready.
  params_ = AlacParams{};
  params_.frameLength = 0;
  params_.sampleRate = 0;
  params_.channels = 0;
  params_.compatVersion = 0;
  params_.bitDepth = 0;
  params_.pb = 0;
  params_.mb = 0;
  params_.kb = 0;
  params_.maxRun = 0;
  params_.maxFrameBytes = 0;
  params_.avgBitRate = 0;
  params_.valid = false;
  ready_ = false;
}

bool AlacDecoder::ready() const {
  return ready_;
}

uint32_t AlacDecoder::frameLength() const {
  return ready_ ? params_.frameLength : 0;
}

uint32_t AlacDecoder::sampleRate() const {
  return ready_ ? params_.sampleRate : 0;
}

uint8_t AlacDecoder::channels() const {
  return ready_ ? params_.channels : 0;
}

bool decodeL16Packet(const uint8_t* packet, size_t len, uint8_t channels,
                     std::vector<int16_t>& outStereoPcm) {
  if (packet == nullptr || len == 0) return false;
  if (channels != 1 && channels != 2) return false;
  const size_t bytesPerFrame = static_cast<size_t>(channels) * 2;
  if (len % bytesPerFrame != 0) return false;

  const size_t frames = len / bytesPerFrame;
  std::vector<int16_t> decoded(frames * 2);
  for (size_t i = 0; i < frames; ++i) {
    const uint8_t* src = packet + i * bytesPerFrame;
    const int16_t first = int16FromBigEndian(src);
    decoded[i * 2] = first;
    decoded[i * 2 + 1] =
        (channels == 1) ? first : int16FromBigEndian(src + 2);
  }
  outStereoPcm = std::move(decoded);
  return true;
}

}  // namespace sr::airplay
