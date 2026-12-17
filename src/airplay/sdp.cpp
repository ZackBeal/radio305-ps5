// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 ZackBeal
#include "airplay/sdp.hpp"

#include <cstdint>
#include <limits>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace sr::airplay {
namespace {

bool isSpace(char c) {
  return c == ' ' || c == '\t' || c == '\r' || c == '\n' || c == '\f' || c == '\v';
}

std::string_view trim(std::string_view text) {
  while (!text.empty() && isSpace(text.front())) text.remove_prefix(1);
  while (!text.empty() && isSpace(text.back())) text.remove_suffix(1);
  return text;
}

bool startsWith(std::string_view text, std::string_view prefix) {
  return text.size() >= prefix.size() && text.substr(0, prefix.size()) == prefix;
}

std::vector<std::string_view> splitWhitespace(std::string_view text) {
  std::vector<std::string_view> tokens;
  size_t i = 0;
  while (i < text.size()) {
    while (i < text.size() && isSpace(text[i])) ++i;
    if (i >= text.size()) break;
    const size_t start = i;
    while (i < text.size() && !isSpace(text[i])) ++i;
    tokens.push_back(text.substr(start, i - start));
  }
  return tokens;
}

std::vector<std::string_view> splitChar(std::string_view text, char delim) {
  std::vector<std::string_view> parts;
  size_t start = 0;
  while (true) {
    const size_t at = text.find(delim, start);
    if (at == std::string_view::npos) {
      parts.push_back(text.substr(start));
      break;
    }
    parts.push_back(text.substr(start, at - start));
    start = at + 1;
  }
  return parts;
}

// Strict unsigned decimal: digits only, no sign, no overflow past uint32.
bool parseUint32(std::string_view text, uint32_t& out) {
  if (text.empty()) return false;
  uint64_t value = 0;
  for (const char c : text) {
    if (c < '0' || c > '9') return false;
    value = value * 10 + static_cast<uint64_t>(c - '0');
    if (value > std::numeric_limits<uint32_t>::max()) return false;
  }
  out = static_cast<uint32_t>(value);
  return true;
}

struct FmtpEntry {
  uint32_t payloadType = 0;
  std::vector<uint32_t> values;
  bool tokensValid = false;
};

struct MBlock {
  std::vector<uint32_t> payloadTypes;
};

struct RtpmapEntry {
  uint32_t payloadType = 0;
  // Index into the m= blocks seen so far, or npos when no m= line preceded it.
  size_t mBlock = static_cast<size_t>(-1);
  bool appleLossless = false;
  uint32_t sampleRate = 0;
  uint32_t channels = 0;
};

}  // namespace

bool parseSdp(std::string_view body, SdpInfo& out) {
  SdpInfo tmp;

  std::vector<MBlock> mBlocks;
  std::vector<RtpmapEntry> rtpmaps;
  std::vector<FmtpEntry> fmtps;
  bool minLatencyBad = false;

  size_t pos = 0;
  while (pos <= body.size()) {
    const size_t nl = body.find('\n', pos);
    const std::string_view raw =
        (nl == std::string_view::npos) ? body.substr(pos) : body.substr(pos, nl - pos);
    const std::string_view line = trim(raw);

    if (!line.empty()) {
      if (startsWith(line, "s=")) {
        tmp.sessionName = std::string(trim(line.substr(2)));
      } else if (startsWith(line, "m=")) {
        MBlock block;
        const std::vector<std::string_view> tokens = splitWhitespace(line.substr(2));
        // m=<media> <port> <proto> <fmt> ...: the payload types start at 3.
        for (size_t i = 3; i < tokens.size(); ++i) {
          uint32_t pt = 0;
          if (parseUint32(tokens[i], pt) && pt <= 255) block.payloadTypes.push_back(pt);
        }
        mBlocks.push_back(std::move(block));
      } else if (startsWith(line, "a=rtpmap:")) {
        const std::vector<std::string_view> tokens =
            splitWhitespace(trim(line.substr(std::string_view("a=rtpmap:").size())));
        uint32_t pt = 0;
        if (tokens.size() == 2 && parseUint32(tokens[0], pt) && pt <= 255) {
          RtpmapEntry entry;
          entry.payloadType = pt;
          if (!mBlocks.empty()) entry.mBlock = mBlocks.size() - 1;
          const std::string_view codecToken = tokens[1];
          if (codecToken == "AppleLossless") {
            entry.appleLossless = true;
            rtpmaps.push_back(std::move(entry));
          } else if (startsWith(codecToken, "L16/")) {
            const std::vector<std::string_view> parts = splitChar(codecToken, '/');
            uint32_t rate = 0;
            uint32_t channels = 0;
            if (parts.size() == 3 && parts[0] == "L16" && parseUint32(parts[1], rate) &&
                rate >= 8000 && rate <= 192000 && parseUint32(parts[2], channels) &&
                (channels == 1 || channels == 2)) {
              entry.sampleRate = rate;
              entry.channels = channels;
              rtpmaps.push_back(std::move(entry));
            }
          }
        }
      } else if (startsWith(line, "a=fmtp:")) {
        FmtpEntry entry;
        const std::vector<std::string_view> tokens =
            splitWhitespace(trim(line.substr(std::string_view("a=fmtp:").size())));
        uint32_t pt = 0;
        if (!tokens.empty() && parseUint32(tokens[0], pt) && pt <= 255) {
          entry.payloadType = pt;
          entry.tokensValid = true;
          for (size_t i = 1; i < tokens.size(); ++i) {
            uint32_t value = 0;
            if (!parseUint32(tokens[i], value)) {
              entry.tokensValid = false;
            } else {
              entry.values.push_back(value);
            }
          }
        }
        fmtps.push_back(std::move(entry));
      } else if (startsWith(line, "a=rsaaeskey:")) {
        tmp.rsaaeskeyB64 =
            std::string(trim(line.substr(std::string_view("a=rsaaeskey:").size())));
      } else if (startsWith(line, "a=aesiv:")) {
        tmp.aesivB64 = std::string(trim(line.substr(std::string_view("a=aesiv:").size())));
      } else if (startsWith(line, "a=min-latency:")) {
        const std::string_view value =
            trim(line.substr(std::string_view("a=min-latency:").size()));
        uint32_t latency = 0;
        if (!parseUint32(value, latency)) {
          minLatencyBad = true;
        } else {
          tmp.minLatencySamples = latency;
        }
      }
      // All other lines (v=, o=, c=, t=, unknown a=, ...) are ignored.
    }

    if (nl == std::string_view::npos) break;
    pos = nl + 1;
  }

  // First supported rtpmap whose payload type the m= line advertises (when
  // an m= line precedes it).
  bool rtpmapValid = false;
  bool isAppleLossless = false;
  uint32_t rtpSampleRate = 0;
  uint32_t rtpChannels = 0;
  for (const RtpmapEntry& entry : rtpmaps) {
    if (entry.mBlock != static_cast<size_t>(-1)) {
      const std::vector<uint32_t>& advertised = mBlocks[entry.mBlock].payloadTypes;
      bool found = false;
      for (const uint32_t pt : advertised) {
        if (pt == entry.payloadType) {
          found = true;
          break;
        }
      }
      if (!found) continue;
    }
    tmp.payloadType = static_cast<uint8_t>(entry.payloadType);
    if (entry.appleLossless) {
      tmp.codec = "AppleLossless";
      isAppleLossless = true;
    } else {
      tmp.codec = "L16";
      rtpSampleRate = entry.sampleRate;
      rtpChannels = entry.channels;
    }
    rtpmapValid = true;
    break;
  }

  if (!rtpmapValid) return false;
  if (minLatencyBad) return false;

  if (isAppleLossless) {
    // Skip malformed fmtp lines: a later valid one for the same type wins.
    const FmtpEntry* match = nullptr;
    for (const FmtpEntry& entry : fmtps) {
      if (entry.payloadType == tmp.payloadType && entry.tokensValid) {
        match = &entry;
        break;
      }
    }
    if (match == nullptr || match->values.size() != 11) return false;
    const std::vector<uint32_t>& v = match->values;
    if (v[1] > 255 || v[2] > 255 || v[3] > 255 || v[4] > 255 || v[5] > 255 || v[6] > 255 ||
        v[7] > 65535) {
      return false;
    }
    // kb (v[5]) in 1..31: ag_dec.c computes (1u << kb), UB for kb >= 32.
    if (v[0] < 1 || v[0] > 4096 || (v[2] != 16 && v[2] != 24) ||
        v[5] < 1 || v[5] >= 32 ||
        (v[6] != 1 && v[6] != 2) || v[10] < 8000 || v[10] > 192000) {
      return false;
    }
    tmp.alac.frameLength = v[0];
    tmp.alac.compatVersion = static_cast<uint8_t>(v[1]);
    tmp.alac.bitDepth = static_cast<uint8_t>(v[2]);
    tmp.alac.pb = static_cast<uint8_t>(v[3]);
    tmp.alac.mb = static_cast<uint8_t>(v[4]);
    tmp.alac.kb = static_cast<uint8_t>(v[5]);
    tmp.alac.channels = static_cast<uint8_t>(v[6]);
    tmp.alac.maxRun = static_cast<uint16_t>(v[7]);
    tmp.alac.maxFrameBytes = v[8];
    tmp.alac.avgBitRate = v[9];
    tmp.alac.sampleRate = v[10];
    tmp.alac.valid = true;
    tmp.sampleRate = tmp.alac.sampleRate;
    tmp.channels = tmp.alac.channels;
  } else {
    tmp.sampleRate = rtpSampleRate;
    tmp.channels = static_cast<uint8_t>(rtpChannels);
  }

  const bool hasRsaKey = !tmp.rsaaeskeyB64.empty();
  const bool hasAesIv = !tmp.aesivB64.empty();
  if (hasRsaKey != hasAesIv) return false;
  tmp.encrypted = hasRsaKey && hasAesIv;

  out = tmp;
  return true;
}

}  // namespace sr::airplay
