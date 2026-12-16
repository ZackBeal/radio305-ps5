// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 ZackBeal
#pragma once
// AirPlay 1 DMAP metadata parsing and the text/parameters volume value:
// pure byte/text functions, no sockets and no threads.
#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>

namespace sr::airplay {

struct TrackMeta {
  std::string title;
  std::string artist;
  std::string album;
};

// Parse an application/x-dmap-tagged body: a sequence of TLV records, each
// a 4-byte tag, a 4-byte big-endian uint32 length, then that many payload
// bytes. Container tags (mlit, cmst, mdcl, mlog, mlcl) are descended into
// recursively, up to depth 4; deeper containers are not opened. The UTF-8
// string tags minm, asar and asal fill title, artist and album. Returns
// false on null or empty input, on truncated records, or on any length
// that overflows or runs past the end of the buffer; `out` is left
// unchanged on failure. When a string tag appears more than once, the
// last value wins.
bool parseDmap(const uint8_t* data, size_t len, TrackMeta& out);

// Parse a text/parameters body for a "volume: <dB>" line (for example
// "volume: -14.4"). The key match is case-insensitive; lines may end
// with LF or CRLF and may have surrounding spaces or tabs. The value
// must be a finite float occupying the whole trimmed value; it is
// clamped into [-144.0f, 0.0f], where -144.0f (or below, before
// clamping) means mute. Returns false, leaving `outDb` unchanged, when
// there is no volume line or the value is malformed or non-finite.
bool parseVolumeParameter(std::string_view body, float& outDb);

}  // namespace sr::airplay
