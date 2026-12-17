// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 ZackBeal
#undef NDEBUG
#include <cassert>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <string>
#include <vector>

#include "airplay/dmap.hpp"

namespace {

using sr::airplay::parseDmap;
using sr::airplay::parseVolumeParameter;
using sr::airplay::TrackMeta;

void appendTag(std::vector<uint8_t>& out, const char* tag,
               const uint8_t* payload, size_t payloadLen) {
  out.push_back(static_cast<uint8_t>(tag[0]));
  out.push_back(static_cast<uint8_t>(tag[1]));
  out.push_back(static_cast<uint8_t>(tag[2]));
  out.push_back(static_cast<uint8_t>(tag[3]));
  const uint32_t len = static_cast<uint32_t>(payloadLen);
  out.push_back(static_cast<uint8_t>((len >> 24) & 0xFFu));
  out.push_back(static_cast<uint8_t>((len >> 16) & 0xFFu));
  out.push_back(static_cast<uint8_t>((len >> 8) & 0xFFu));
  out.push_back(static_cast<uint8_t>(len & 0xFFu));
  out.insert(out.end(), payload, payload + payloadLen);
}

void appendTag(std::vector<uint8_t>& out, const char* tag,
               const std::string& payload) {
  appendTag(out, tag, reinterpret_cast<const uint8_t*>(payload.data()),
            payload.size());
}

void appendTag(std::vector<uint8_t>& out, const char* tag,
               const std::vector<uint8_t>& payload) {
  appendTag(out, tag, payload.data(), payload.size());
}

std::vector<uint8_t> wrap(const char* tag, const std::vector<uint8_t>& inner) {
  std::vector<uint8_t> out;
  appendTag(out, tag, inner);
  return out;
}

std::vector<uint8_t> nestedMlit(int containers, const std::string& title) {
  std::vector<uint8_t> inner;
  appendTag(inner, "minm", title);
  for (int i = 0; i < containers; ++i) {
    inner = wrap("mlit", inner);
  }
  return inner;
}

bool near(float a, float b) { return std::fabs(a - b) < 1e-4f; }

void testNestedTrack() {
  std::vector<uint8_t> inner;
  appendTag(inner, "minm", std::string("Song Title"));
  appendTag(inner, "asar", std::string("The Artist"));
  appendTag(inner, "asal", std::string("The Album"));
  appendTag(inner, "asai", std::vector<uint8_t>{0x00, 0x01});  // ignored tag
  const std::vector<uint8_t> body = wrap("mlit", inner);

  TrackMeta meta;
  assert(parseDmap(body.data(), body.size(), meta));
  assert(meta.title == "Song Title");
  assert(meta.artist == "The Artist");
  assert(meta.album == "The Album");
}

void testTopLevelAndOtherContainers() {
  std::vector<uint8_t> inner;
  appendTag(inner, "minm", std::string("Bare"));
  appendTag(inner, "asar", std::string("Somebody"));
  TrackMeta meta;
  assert(parseDmap(inner.data(), inner.size(), meta));
  assert(meta.title == "Bare");
  assert(meta.artist == "Somebody");
  assert(meta.album.empty());

  const char* containers[] = {"cmst", "mdcl", "mlog", "mlcl"};
  for (const char* tag : containers) {
    std::vector<uint8_t> leaf;
    appendTag(leaf, "asal", std::string("Album X"));
    const std::vector<uint8_t> body = wrap(tag, leaf);
    TrackMeta m;
    assert(parseDmap(body.data(), body.size(), m));
    assert(m.album == "Album X");
  }
}

void testUtf8() {
  const std::string title = "Caf\xc3\xa9 \xe2\x80\x9cLive\xe2\x80\x9d";
  const std::string artist = "Bj\xc3\xb6rk \xc3\x9e\xc3\xb3r";
  std::vector<uint8_t> inner;
  appendTag(inner, "minm", title);
  appendTag(inner, "asar", artist);
  const std::vector<uint8_t> body = wrap("mlit", inner);

  TrackMeta meta;
  assert(parseDmap(body.data(), body.size(), meta));
  assert(meta.title == title);
  assert(meta.artist == artist);
}

void testMalformed() {
  TrackMeta meta;
  meta.title = "keep";

  assert(!parseDmap(nullptr, 0, meta));
  assert(!parseDmap(nullptr, 4, meta));
  const uint8_t* empty = reinterpret_cast<const uint8_t*>("");
  assert(!parseDmap(empty, 0, meta));

  // Truncated header: fewer than 8 bytes.
  const std::vector<uint8_t> shortHeader = {'m', 'l', 'i', 't', 0x00};
  assert(!parseDmap(shortHeader.data(), shortHeader.size(), meta));

  // Declared payload longer than the buffer.
  std::vector<uint8_t> shortPayload;
  appendTag(shortPayload, "minm", std::string("abc"));
  shortPayload.resize(shortPayload.size() - 1);
  assert(!parseDmap(shortPayload.data(), shortPayload.size(), meta));

  // Overflowing length fields must be rejected, not wrapped.
  const uint32_t badLens[] = {0xFFFFFFFFu, 0x7FFFFFFFu, 0x00010000u};
  for (uint32_t badLen : badLens) {
    std::vector<uint8_t> buf = {'m', 'i', 'n', 'm',
                                static_cast<uint8_t>((badLen >> 24) & 0xFFu),
                                static_cast<uint8_t>((badLen >> 16) & 0xFFu),
                                static_cast<uint8_t>((badLen >> 8) & 0xFFu),
                                static_cast<uint8_t>(badLen & 0xFFu),
                                'x'};
    assert(!parseDmap(buf.data(), buf.size(), meta));
  }

  // Truncation inside a nested container is still malformed.
  std::vector<uint8_t> inner;
  appendTag(inner, "minm", std::string("abc"));
  inner.resize(inner.size() - 2);
  const std::vector<uint8_t> body = wrap("mlit", inner);
  assert(!parseDmap(body.data(), body.size(), meta));

  // Trailing garbage after a valid record.
  std::vector<uint8_t> trailing;
  appendTag(trailing, "minm", std::string("ok"));
  trailing.push_back(0x00);
  assert(!parseDmap(trailing.data(), trailing.size(), meta));

  // Failures leave `out` unchanged.
  assert(meta.title == "keep");
}

void testDepthCap() {
  // Four nested containers: the string tag is still reached.
  const std::vector<uint8_t> atCap = nestedMlit(4, "Deep Song");
  TrackMeta meta;
  assert(parseDmap(atCap.data(), atCap.size(), meta));
  assert(meta.title == "Deep Song");

  // Five nested containers: the inner container is not opened, so the
  // title is not extracted, but the outer records are still well formed.
  const std::vector<uint8_t> pastCap = nestedMlit(8, "Too Deep");
  TrackMeta deep;
  assert(parseDmap(pastCap.data(), pastCap.size(), deep));
  assert(deep.title.empty());
}

void testVolume() {
  float db = 123.0f;
  assert(parseVolumeParameter("volume: -14.4", db));
  assert(near(db, -14.4f));

  assert(parseVolumeParameter("volume: -14.4\r\n", db));
  assert(near(db, -14.4f));

  assert(parseVolumeParameter("VOLUME: -3.25\n", db));
  assert(near(db, -3.25f));

  assert(parseVolumeParameter("Volume:\t-20.0\r\n", db));
  assert(near(db, -20.0f));

  // Other lines come first; LF-only endings work.
  assert(parseVolumeParameter("foo: 1\nvolume: -9.5\nbar: 2\n", db));
  assert(near(db, -9.5f));

  // No space after the colon, and surrounding spaces are trimmed.
  assert(parseVolumeParameter("volume:-7.5", db));
  assert(near(db, -7.5f));
  assert(parseVolumeParameter("  volume  :   -1.25  \r\n", db));
  assert(near(db, -1.25f));

  // Locale-independent number grammar: '.' is the separator, an exponent
  // works, and a comma decimal separator is never accepted.
  assert(parseVolumeParameter("volume: -1.5e1", db));
  assert(near(db, -15.0f));
  assert(parseVolumeParameter("volume: -.5", db));
  assert(near(db, -0.5f));
  assert(parseVolumeParameter("volume: -14.4E0", db));
  assert(near(db, -14.4f));
  assert(!parseVolumeParameter("volume: -14,4", db));
  assert(!parseVolumeParameter("volume: -1e", db));
  assert(!parseVolumeParameter("volume: -1e+", db));
  assert(!parseVolumeParameter("volume: e3", db));
  assert(!parseVolumeParameter("volume: .", db));
  assert(!parseVolumeParameter("volume: -", db));
  assert(!parseVolumeParameter("volume: 0x1p3", db));

  // Range: 0.0 is the top, -144.0 is mute, values outside are clamped.
  assert(parseVolumeParameter("volume: 0.0", db));
  assert(near(db, 0.0f));
  assert(parseVolumeParameter("volume: -144.0", db));
  assert(near(db, -144.0f));
  assert(parseVolumeParameter("volume: -200.0", db));
  assert(near(db, -144.0f));
  assert(parseVolumeParameter("volume: 5.0", db));
  assert(near(db, 0.0f));

  // Rejections leave outDb unchanged.
  db = -33.0f;
  assert(!parseVolumeParameter("", db));
  assert(!parseVolumeParameter("gain: -3.0\r\n", db));
  assert(!parseVolumeParameter("volume:", db));
  assert(!parseVolumeParameter("volume: \r\n", db));
  assert(!parseVolumeParameter("volume: loud", db));
  assert(!parseVolumeParameter("volume: -3.0 extra", db));
  assert(!parseVolumeParameter("volume: nan", db));
  assert(!parseVolumeParameter("volume: inf", db));
  assert(!parseVolumeParameter("volume: -inf", db));
  assert(!parseVolumeParameter("myvolume: -3.0", db));
  assert(near(db, -33.0f));
}

}  // namespace

int main() {
  testNestedTrack();
  testTopLevelAndOtherContainers();
  testUtf8();
  testMalformed();
  testDepthCap();
  testVolume();
  std::printf("airplay_dmap_test: ok\n");
  return 0;
}
