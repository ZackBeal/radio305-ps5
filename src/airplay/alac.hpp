// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 ZackBeal
#pragma once
// AirPlay 1 (RAOP) Apple Lossless packet decoding, plus the plain L16
// fallback. The vendored Apple ALAC decoder is kept private to alac.cpp
// behind this small wrapper, so callers only see std::vector PCM.
// Decoded output is always interleaved stereo int16_t at the configured
// sample rate: mono sources are duplicated into both channels and
// 24-bit sources are downshifted by 8 bits.
#include <cstddef>
#include <cstdint>
#include <memory>
#include <vector>

#include "airplay/sdp.hpp"

namespace sr::airplay {

class AlacDecoder {
 public:
  AlacDecoder();
  ~AlacDecoder();
  AlacDecoder(const AlacDecoder&) = delete;
  AlacDecoder& operator=(const AlacDecoder&) = delete;

  // Validate params and initialise the Apple decoder from the packed
  // 24-byte big-endian ALACSpecificConfig cookie. Requires frameLength
  // in [1, 4096], channels 1 or 2, bitDepth 16 or 24, and sampleRate in
  // [8000, 192000]. On failure the decoder is left not ready. May be
  // called again to reconfigure.
  bool init(const AlacParams& params);

  // Decode one RTP payload packet into interleaved stereo int16_t
  // samples (outStereoPcm is replaced on success and left unchanged on
  // failure). Rejects null, empty and over 16384 byte packets and any
  // packet the Apple decoder reports as corrupt. A packet may declare
  // fewer samples than frameLength (a partial frame); the output then
  // holds only those samples.
  bool decodePacket(const uint8_t* packet, size_t len,
                    std::vector<int16_t>& outStereoPcm);

  // Return to the uninitialised state: not ready, getters report zero,
  // and init() must be called again before decoding.
  void reset();

  bool ready() const;
  uint32_t frameLength() const;
  uint32_t sampleRate() const;
  uint8_t channels() const;

 private:
  struct Impl;
  std::unique_ptr<Impl> impl_;
  AlacParams params_{};
  bool ready_ = false;
};

// Convert one L16 RTP payload (big-endian 16-bit PCM, mono or stereo)
// to interleaved stereo int16_t samples, duplicating mono into both
// channels. Rejects null input, channels other than 1 or 2, empty
// input and lengths that are not a whole number of frames. On failure
// outStereoPcm is left unchanged.
bool decodeL16Packet(const uint8_t* packet, size_t len, uint8_t channels,
                     std::vector<int16_t>& outStereoPcm);

}  // namespace sr::airplay
