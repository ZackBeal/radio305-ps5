// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 ZackBeal
#include "dmap.hpp"

#include <cmath>
#include <cstdlib>
#include <limits>
#include <string>

namespace sr::airplay {
namespace {

constexpr int kMaxDepth = 4;

bool isContainerTag(const char* tag) {
  return (tag[0] == 'm' && tag[1] == 'l' && tag[2] == 'i' && tag[3] == 't') ||
         (tag[0] == 'c' && tag[1] == 'm' && tag[2] == 's' && tag[3] == 't') ||
         (tag[0] == 'm' && tag[1] == 'd' && tag[2] == 'c' && tag[3] == 'l') ||
         (tag[0] == 'm' && tag[1] == 'l' && tag[2] == 'o' && tag[3] == 'g') ||
         (tag[0] == 'm' && tag[1] == 'l' && tag[2] == 'c' && tag[3] == 'l');
}

bool tagEquals(const char* tag, char a, char b, char c, char d) {
  return tag[0] == a && tag[1] == b && tag[2] == c && tag[3] == d;
}

bool parseRange(const uint8_t* data, size_t len, int depth, TrackMeta& out) {
  size_t offset = 0;
  while (offset < len) {
    const size_t remaining = len - offset;
    if (remaining < 8) {
      return false;
    }
    const uint8_t* const header = data + offset;
    const char tag[4] = {static_cast<char>(header[0]), static_cast<char>(header[1]),
                         static_cast<char>(header[2]), static_cast<char>(header[3])};
    const uint32_t payloadLen = (static_cast<uint32_t>(header[4]) << 24) |
                                (static_cast<uint32_t>(header[5]) << 16) |
                                (static_cast<uint32_t>(header[6]) << 8) |
                                static_cast<uint32_t>(header[7]);
    // Compare in 64 bits so the check itself cannot overflow on any
    // size_t width, then confirm the payload fits in what is left.
    if (static_cast<uint64_t>(payloadLen) >
        static_cast<uint64_t>(remaining - 8)) {
      return false;
    }
    if (static_cast<uint64_t>(payloadLen) >
        static_cast<uint64_t>(std::numeric_limits<size_t>::max())) {
      return false;
    }
    const size_t payloadSize = static_cast<size_t>(payloadLen);
    const uint8_t* const payload = header + 8;

    if (isContainerTag(tag)) {
      if (depth < kMaxDepth && payloadSize > 0 &&
          !parseRange(payload, payloadSize, depth + 1, out)) {
        return false;
      }
      if (depth < kMaxDepth && payloadSize == 0) {
        // Empty container: valid, nothing inside to extract.
      }
    } else if (tagEquals(tag, 'm', 'i', 'n', 'm')) {
      out.title.assign(reinterpret_cast<const char*>(payload), payloadSize);
    } else if (tagEquals(tag, 'a', 's', 'a', 'r')) {
      out.artist.assign(reinterpret_cast<const char*>(payload), payloadSize);
    } else if (tagEquals(tag, 'a', 's', 'a', 'l')) {
      out.album.assign(reinterpret_cast<const char*>(payload), payloadSize);
    }
    offset += 8 + payloadSize;
  }
  return offset == len;
}

char lowerAscii(char c) {
  if (c >= 'A' && c <= 'Z') {
    return static_cast<char>(c - 'A' + 'a');
  }
  return c;
}

std::string_view trimSpacesTabs(std::string_view text) {
  while (!text.empty() && (text.front() == ' ' || text.front() == '\t')) {
    text.remove_prefix(1);
  }
  while (!text.empty() && (text.back() == ' ' || text.back() == '\t')) {
    text.remove_suffix(1);
  }
  return text;
}

bool equalsVolumeKey(std::string_view key) {
  const char expected[6] = {'v', 'o', 'l', 'u', 'm', 'e'};
  if (key.size() != 6) {
    return false;
  }
  for (size_t i = 0; i < 6; ++i) {
    if (lowerAscii(key[i]) != expected[i]) {
      return false;
    }
  }
  return true;
}

}  // namespace

bool parseDmap(const uint8_t* data, size_t len, TrackMeta& out) {
  if (data == nullptr || len == 0) {
    return false;
  }
  TrackMeta parsed;
  if (!parseRange(data, len, 0, parsed)) {
    return false;
  }
  out = parsed;
  return true;
}

bool parseVolumeParameter(std::string_view body, float& outDb) {
  size_t lineStart = 0;
  while (lineStart <= body.size()) {
    size_t lineEnd = body.find('\n', lineStart);
    if (lineEnd == std::string_view::npos) {
      lineEnd = body.size();
    }
    std::string_view line = body.substr(lineStart, lineEnd - lineStart);
    if (!line.empty() && line.back() == '\r') {
      line.remove_suffix(1);
    }

    const size_t colon = line.find(':');
    if (colon != std::string_view::npos) {
      const std::string_view key = trimSpacesTabs(line.substr(0, colon));
      if (equalsVolumeKey(key)) {
        const std::string_view valueText =
            trimSpacesTabs(line.substr(colon + 1));
        if (valueText.empty()) {
          return false;
        }
        const std::string value(valueText);
        char* end = nullptr;
        const float valueFloat = std::strtof(value.c_str(), &end);
        if (end == value.c_str() || end != value.c_str() + value.size()) {
          return false;
        }
        if (!std::isfinite(valueFloat)) {
          return false;
        }
        float clamped = valueFloat;
        if (clamped > 0.0f) {
          clamped = 0.0f;
        } else if (clamped < -144.0f) {
          clamped = -144.0f;
        }
        outDb = clamped;
        return true;
      }
    }

    if (lineEnd == body.size()) {
      break;
    }
    lineStart = lineEnd + 1;
  }
  return false;
}

}  // namespace sr::airplay
