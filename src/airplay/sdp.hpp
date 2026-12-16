// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 ZackBeal
#pragma once
// SDP body parsing for AirPlay 1 (RAOP) ANNOUNCE requests: pure text
// parsing, no sockets and no threads. Recognises the rtpmap, fmtp,
// rsaaeskey, aesiv, and min-latency attributes plus the session name.
#include <cstdint>
#include <string>
#include <string_view>

namespace sr::airplay {

struct AlacParams {
  uint32_t frameLength = 352;
  uint8_t compatVersion = 0;
  uint8_t bitDepth = 16;
  uint8_t pb = 40;
  uint8_t mb = 10;
  uint8_t kb = 14;
  uint8_t channels = 2;
  uint16_t maxRun = 255;
  uint32_t maxFrameBytes = 0;
  uint32_t avgBitRate = 0;
  uint32_t sampleRate = 44100;
  bool valid = false;
};

struct SdpInfo {
  uint8_t payloadType = 96;
  std::string codec;
  uint32_t sampleRate = 44100;
  uint8_t channels = 2;
  AlacParams alac;
  std::string rsaaeskeyB64;
  std::string aesivB64;
  bool encrypted = false;
  uint32_t minLatencySamples = 0;
  std::string sessionName;
};

// Parse an SDP body (CRLF or LF line endings, whitespace trimmed).
// Requires a valid rtpmap line naming AppleLossless or L16/<rate>/<channels>;
// AppleLossless additionally requires a valid 11-field fmtp line for the
// same payload type. Returns false if only one of rsaaeskey/aesiv is
// present with a non-empty value; encrypted is set only when both are
// non-empty. Unknown lines are ignored. On failure `out` is unchanged.
bool parseSdp(std::string_view body, SdpInfo& out);

}  // namespace sr::airplay
