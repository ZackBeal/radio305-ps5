// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 ZackBeal
// Host tests for sr::StreamingAudio: MP3 delegation, streaming RIFF/WAVE
// decoding and raw big-endian L16 PCM, all read back as stereo int16.
// MP3 asset: argv[1] may be the MP3 file or its directory; default is
// tests/assets/music/a.mp3, and the MP3 section is skipped without it.
#undef NDEBUG
#include <cassert>
#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>
#include <utility>
#include <vector>

#include "audio/streaming_audio.hpp"

using sr::StreamFormat;
using sr::StreamingAudio;

namespace {

void appendU16Le(std::vector<uint8_t>& out, uint16_t v) {
  out.push_back(static_cast<uint8_t>(v & 0xFF));
  out.push_back(static_cast<uint8_t>((v >> 8) & 0xFF));
}

void appendU32Le(std::vector<uint8_t>& out, uint32_t v) {
  for (int i = 0; i < 4; ++i) out.push_back(static_cast<uint8_t>((v >> (8 * i)) & 0xFF));
}

void appendFourCc(std::vector<uint8_t>& out, const char* id) {
  for (int i = 0; i < 4; ++i) out.push_back(static_cast<uint8_t>(id[i]));
}

void appendChunk(std::vector<uint8_t>& out, const char* id,
                 const std::vector<uint8_t>& payload) {
  appendFourCc(out, id);
  appendU32Le(out, static_cast<uint32_t>(payload.size()));
  out.insert(out.end(), payload.begin(), payload.end());
  if (payload.size() % 2 != 0) out.push_back(0);  // RIFF pad byte
}

// subTag 0 = plain fmt chunk; otherwise WAVE_FORMAT_EXTENSIBLE with the
// given subformat tag (1 = PCM, 3 = IEEE float).
void appendFmtChunk(std::vector<uint8_t>& out, uint16_t tag, uint16_t channels,
                    uint32_t rate, uint16_t bits, uint16_t subTag = 0) {
  std::vector<uint8_t> fmt;
  const uint16_t blockAlign = static_cast<uint16_t>(channels * (bits / 8));
  appendU16Le(fmt, tag);
  appendU16Le(fmt, channels);
  appendU32Le(fmt, rate);
  appendU32Le(fmt, rate * blockAlign);
  appendU16Le(fmt, blockAlign);
  appendU16Le(fmt, bits);
  if (subTag != 0) {
    appendU16Le(fmt, 22);     // size of the extension, after this field
    appendU16Le(fmt, bits);   // valid bits per sample
    appendU32Le(fmt, channels == 1 ? 1u : 3u);  // channel mask
    appendU32Le(fmt, subTag);                  // GUID data1 = subformat tag
    static const uint8_t kTail[12] = {0x00, 0x00, 0x10, 0x00, 0x80, 0x00,
                                      0x00, 0xAA, 0x00, 0x38, 0x9B, 0x71};
    fmt.insert(fmt.end(), kTail, kTail + sizeof(kTail));
  }
  appendChunk(out, "fmt ", fmt);
}

std::vector<uint8_t> makeWav(const std::vector<uint8_t>& chunks,
                             bool streamingSize = false) {
  std::vector<uint8_t> out;
  appendFourCc(out, "RIFF");
  appendU32Le(out, streamingSize ? 0xFFFFFFFFu
                                 : static_cast<uint32_t>(4 + chunks.size()));
  appendFourCc(out, "WAVE");
  out.insert(out.end(), chunks.begin(), chunks.end());
  return out;
}

void appendS16Le(std::vector<uint8_t>& out, int16_t v) {
  appendU16Le(out, static_cast<uint16_t>(v));
}

void appendS24Le(std::vector<uint8_t>& out, int32_t v) {
  const uint32_t bits = static_cast<uint32_t>(v) & 0xFFFFFFu;
  out.push_back(static_cast<uint8_t>(bits & 0xFF));
  out.push_back(static_cast<uint8_t>((bits >> 8) & 0xFF));
  out.push_back(static_cast<uint8_t>((bits >> 16) & 0xFF));
}

void appendFloatLe(std::vector<uint8_t>& out, float f) {
  uint32_t bits = 0;
  std::memcpy(&bits, &f, sizeof(bits));
  appendU32Le(out, bits);
}

std::vector<uint8_t> pcm16Stereo(const std::vector<std::pair<int16_t, int16_t>>& frames) {
  std::vector<uint8_t> out;
  for (const auto& f : frames) {
    appendS16Le(out, f.first);
    appendS16Le(out, f.second);
  }
  return out;
}

std::vector<uint8_t> pcm16Mono(const std::vector<int16_t>& samples) {
  std::vector<uint8_t> out;
  for (const int16_t s : samples) appendS16Le(out, s);
  return out;
}

void pushChunked(StreamingAudio& d, const std::vector<uint8_t>& bytes, std::size_t chunk) {
  for (std::size_t off = 0; off < bytes.size();) {
    const std::size_t n = std::min(chunk, bytes.size() - off);
    d.push(bytes.data() + off, n);
    off += n;
  }
}

// finish() then read until drained.
std::vector<int16_t> drainAll(StreamingAudio& d) {
  d.finish();
  std::vector<int16_t> out;
  std::vector<int16_t> buf(64 * 2);
  for (std::size_t guard = 0;; ++guard) {
    assert(guard < 10000000);
    const std::size_t n = d.read(buf.data(), 64);
    if (n == 0) break;
    out.insert(out.end(), buf.data(), buf.data() + n * 2);
  }
  int16_t scratch[4] = {};
  assert(d.read(scratch, 4) == 0);  // stays drained
  return out;
}

void expectStereo(const std::vector<int16_t>& got,
                  const std::vector<std::pair<int16_t, int16_t>>& expected) {
  assert(got.size() == expected.size() * 2);
  for (std::size_t i = 0; i < expected.size(); ++i) {
    assert(got[i * 2] == expected[i].first);
    assert(got[i * 2 + 1] == expected[i].second);
  }
}

void expectStereoClose(const std::vector<int16_t>& got,
                       const std::vector<std::pair<float, float>>& expected,
                       int tolerance) {
  assert(got.size() == expected.size() * 2);
  for (std::size_t i = 0; i < expected.size(); ++i) {
    const int wantL = int(std::lround(expected[i].first * 32767.0f));
    const int wantR = int(std::lround(expected[i].second * 32767.0f));
    int diffL = int(got[i * 2]) - wantL;
    int diffR = int(got[i * 2 + 1]) - wantR;
    if (diffL < 0) diffL = -diffL;
    if (diffR < 0) diffR = -diffR;
    assert(diffL <= tolerance);
    assert(diffR <= tolerance);
  }
}

bool readFile(const std::string& path, std::vector<uint8_t>& out) {
  FILE* f = std::fopen(path.c_str(), "rb");
  if (!f) return false;
  std::fseek(f, 0, SEEK_END);
  const long n = std::ftell(f);
  std::fseek(f, 0, SEEK_SET);
  if (n <= 0) {
    std::fclose(f);
    return false;
  }
  out.resize(static_cast<std::size_t>(n));
  const bool ok = std::fread(out.data(), 1, out.size(), f) == out.size();
  std::fclose(f);
  return ok;
}

std::string mp3AssetPath(int argc, char** argv) {
  if (argc > 1) {
    std::string a = argv[1];
    if (a.size() >= 4 && a.compare(a.size() - 4, 4, ".mp3") == 0) return a;
    return a + "/a.mp3";
  }
  return "tests/assets/music/a.mp3";
}

void hintSelection() {
  {
    StreamingAudio d("audio/mpeg");
    assert(d.format() == StreamFormat::Mp3);
    assert(std::strcmp(d.formatName(), "mp3") == 0);
    assert(!d.ready() && d.rate() == 0 && d.channels() == 0 && !d.failed());
  }
  {
    StreamingAudio d("audio/mp3");
    assert(d.format() == StreamFormat::Mp3);
  }
  {
    StreamingAudio d("audio/x-wav");
    assert(d.format() == StreamFormat::Wav);
    assert(std::strcmp(d.formatName(), "wav") == 0);
  }
  {
    StreamingAudio d("audio/vnd.wave");
    assert(d.format() == StreamFormat::Wav);
  }
  {
    // Generic Content-Type falls back to the protocolInfo hint.
    StreamingAudio d("application/octet-stream", "http-get:*:audio/wav:*");
    assert(d.format() == StreamFormat::Wav);
  }
  {
    StreamingAudio d("audio/L16");
    assert(d.format() == StreamFormat::L16);
    assert(std::strcmp(d.formatName(), "l16") == 0);
    assert(d.ready() && d.rate() == 44100 && d.channels() == 2);
  }
  {
    // Token and parameter names are case-insensitive.
    StreamingAudio d("Audio/L16;RATE=48000;CHANNELS=1");
    assert(d.format() == StreamFormat::L16);
    assert(d.ready() && d.rate() == 48000 && d.channels() == 1);
  }
  {
    StreamingAudio d("", "http-get:*:audio/L16;rate=22050;channels=1:*");
    assert(d.format() == StreamFormat::L16);
    assert(d.rate() == 22050 && d.channels() == 1);
  }
  {
    // Out-of-range L16 parameters are clamped to the sanity ranges.
    StreamingAudio d("audio/L16;rate=999999;channels=9");
    assert(d.rate() == 192000 && d.channels() == 2);
  }
  {
    StreamingAudio d;
    int16_t out[4] = {};
    assert(d.format() == StreamFormat::Unknown);
    assert(!d.ready() && d.rate() == 0 && d.channels() == 0);
    assert(d.read(out, 4) == 0);
    d.finish();  // sniff fallback: MP3, even with no bytes at all
    assert(d.format() == StreamFormat::Mp3);
    assert(!d.ready() && !d.failed());
    assert(d.read(out, 4) == 0);
  }
  std::puts("hintSelection: ok");
}

void garbageFallback() {
  StreamingAudio d;
  const char* part1 = "this is no";
  d.push(reinterpret_cast<const uint8_t*>(part1), std::strlen(part1));
  assert(d.format() == StreamFormat::Unknown);  // still waiting for 16 bytes
  const char* part2 = "t audio at all....";
  d.push(reinterpret_cast<const uint8_t*>(part2), std::strlen(part2));
  assert(d.format() == StreamFormat::Mp3);  // fell back after 16 bytes
  assert(drainAll(d).empty());
  assert(!d.ready());
  assert(d.failed());  // sniffed garbage fed to MP3 fails, and propagates
  std::puts("garbageFallback: ok");
}

std::vector<uint8_t> simpleWav16Stereo(
    const std::vector<std::pair<int16_t, int16_t>>& frames, uint32_t rate = 44100) {
  std::vector<uint8_t> chunks;
  appendFmtChunk(chunks, 1, 2, rate, 16);
  appendChunk(chunks, "data", pcm16Stereo(frames));
  return makeWav(chunks);
}

void wav16Stereo() {
  const std::vector<std::pair<int16_t, int16_t>> frames = {
      {0, 0}, {1000, -1000}, {32767, -32768}, {-32768, 32767}, {12345, -2222}};
  StreamingAudio d("audio/wav");
  const std::vector<uint8_t> bytes = simpleWav16Stereo(frames);
  pushChunked(d, bytes, bytes.size());
  assert(d.ready() && d.rate() == 44100 && d.channels() == 2);
  assert(!d.failed());
  expectStereo(drainAll(d), frames);
  std::puts("wav16Stereo: ok");
}

void wav16Mono() {
  const std::vector<int16_t> samples = {111, -222, 333, -32768, 32767};
  std::vector<uint8_t> chunks;
  appendFmtChunk(chunks, 1, 1, 22050, 16);
  appendChunk(chunks, "data", pcm16Mono(samples));
  StreamingAudio d("audio/wav");
  pushChunked(d, makeWav(chunks), 4096);
  assert(d.ready() && d.rate() == 22050 && d.channels() == 1);
  std::vector<std::pair<int16_t, int16_t>> expected;
  for (const int16_t s : samples) expected.emplace_back(s, s);  // mono duplicated
  expectStereo(drainAll(d), expected);
  std::puts("wav16Mono: ok");
}

void wav24Stereo() {
  // Stored samples are the expected outputs shifted left by 8 bits.
  const std::vector<std::pair<int16_t, int16_t>> expected = {
      {0, 0}, {4660, -4660}, {32767, -32768}, {256, -256}};
  std::vector<uint8_t> data;
  for (const auto& f : expected) {
    appendS24Le(data, int32_t(f.first) << 8);
    appendS24Le(data, int32_t(f.second) << 8);
  }
  std::vector<uint8_t> chunks;
  appendFmtChunk(chunks, 1, 2, 48000, 24);
  appendChunk(chunks, "data", data);
  StreamingAudio d("audio/wav");
  pushChunked(d, makeWav(chunks), 5);  // odd chunking crosses 24-bit samples
  assert(d.ready() && d.rate() == 48000 && d.channels() == 2);
  expectStereo(drainAll(d), expected);
  std::puts("wav24Stereo: ok");
}

void wavFloatStereo() {
  const std::vector<std::pair<float, float>> frames = {
      {0.0f, 0.0f}, {0.5f, -0.5f}, {1.0f, -1.0f}, {0.25f, -0.25f}, {2.0f, -2.0f}};
  std::vector<uint8_t> data;
  for (const auto& f : frames) {
    appendFloatLe(data, f.first);
    appendFloatLe(data, f.second);
  }
  std::vector<uint8_t> chunks;
  appendFmtChunk(chunks, 3, 2, 44100, 32);
  appendChunk(chunks, "data", data);
  StreamingAudio d("audio/wav");
  pushChunked(d, makeWav(chunks), 4096);
  assert(d.ready() && !d.failed());
  // Values beyond +/-1 clamp, so expect 1.0/-1.0 for the last frame.
  const std::vector<std::pair<float, float>> want = {
      {0.0f, 0.0f}, {0.5f, -0.5f}, {1.0f, -1.0f}, {0.25f, -0.25f}, {1.0f, -1.0f}};
  expectStereoClose(drainAll(d), want, 1);
  std::puts("wavFloatStereo: ok");
}

void wavExtraChunks() {
  const std::vector<std::pair<int16_t, int16_t>> frames = {{10, 20}, {-30, -40}, {50, -60}};
  std::vector<uint8_t> chunks;
  appendChunk(chunks, "JUNK", std::vector<uint8_t>{1, 2, 3});         // odd size + pad
  appendFmtChunk(chunks, 1, 2, 44100, 16);
  appendChunk(chunks, "LIST", std::vector<uint8_t>{'I', 'N', 'F', 'O', 'x'});  // odd + pad
  appendChunk(chunks, "id3 ", std::vector<uint8_t>{9, 9, 9, 9});
  appendChunk(chunks, "data", pcm16Stereo(frames));
  StreamingAudio d("audio/wav");
  pushChunked(d, makeWav(chunks), 4096);
  assert(d.ready() && !d.failed());
  expectStereo(drainAll(d), frames);
  std::puts("wavExtraChunks: ok");
}

void wavExtensible() {
  {
    const std::vector<std::pair<int16_t, int16_t>> frames = {{100, -100}, {200, -200}};
    std::vector<uint8_t> chunks;
    appendFmtChunk(chunks, 0xFFFE, 2, 44100, 16, 1);  // PCM subformat
    appendChunk(chunks, "data", pcm16Stereo(frames));
    StreamingAudio d("audio/wav");
    pushChunked(d, makeWav(chunks), 4096);
    assert(d.ready() && !d.failed());
    expectStereo(drainAll(d), frames);
  }
  {
    std::vector<uint8_t> data;
    appendFloatLe(data, 0.5f);
    appendFloatLe(data, -0.5f);
    std::vector<uint8_t> chunks;
    appendFmtChunk(chunks, 0xFFFE, 2, 44100, 32, 3);  // float subformat
    appendChunk(chunks, "data", data);
    StreamingAudio d("audio/wav");
    pushChunked(d, makeWav(chunks), 4096);
    assert(d.ready() && !d.failed());
    expectStereoClose(drainAll(d), {{0.5f, -0.5f}}, 1);
  }
  std::puts("wavExtensible: ok");
}

void wavChunkedFeeding(std::size_t chunkSize, bool withHint) {
  const std::vector<std::pair<int16_t, int16_t>> frames = {
      {1, -1}, {2000, -2000}, {32767, -32768}, {-32768, 32767}, {42, -42}, {0, 7}};
  const std::vector<uint8_t> bytes = simpleWav16Stereo(frames);
  StreamingAudio d(withHint ? "audio/wav" : "");
  std::vector<int16_t> got;
  int16_t buf[3 * 2] = {};  // small reads, interleaved with 1/7-byte pushes
  for (std::size_t off = 0; off < bytes.size();) {
    const std::size_t n = std::min(chunkSize, bytes.size() - off);
    d.push(bytes.data() + off, n);
    off += n;
    std::size_t framesRead = 0;
    while ((framesRead = d.read(buf, 3)) > 0) {
      got.insert(got.end(), buf, buf + framesRead * 2);
    }
  }
  assert(d.ready() && !d.failed());
  d.finish();
  std::size_t framesRead = 0;
  while ((framesRead = d.read(buf, 3)) > 0) {
    got.insert(got.end(), buf, buf + framesRead * 2);
  }
  expectStereo(got, frames);
}

void wavStreamingSize() {
  const std::vector<std::pair<int16_t, int16_t>> frames = {{5, -5}, {6, -6}};
  std::vector<uint8_t> chunks;
  appendFmtChunk(chunks, 1, 2, 44100, 16);
  // A data chunk with the 0xFFFFFFFF streaming size: samples run to EOF.
  appendFourCc(chunks, "data");
  appendU32Le(chunks, 0xFFFFFFFFu);
  const std::vector<uint8_t> payload = pcm16Stereo(frames);
  chunks.insert(chunks.end(), payload.begin(), payload.end());
  const std::vector<uint8_t> bytes = makeWav(chunks, true);  // RIFF size also streaming
  StreamingAudio d("audio/wav");
  pushChunked(d, bytes, 4096);
  assert(d.ready());
  int16_t buf[2 * 2] = {};
  assert(d.read(buf, 2) == 2);  // available before finish()
  assert(buf[0] == 5 && buf[1] == -5 && buf[2] == 6 && buf[3] == -6);
  d.finish();
  assert(!d.failed());
  assert(d.read(buf, 2) == 0);
  std::puts("wavStreamingSize: ok");
}

void expectInvalidWav(const std::vector<uint8_t>& bytes, bool finishFirst) {
  StreamingAudio d("audio/wav");
  pushChunked(d, bytes, 4096);
  if (finishFirst) d.finish();
  assert(d.failed());
  assert(!d.ready());
  int16_t buf[4] = {};
  assert(d.read(buf, 4) == 0);
}

void wavInvalidRejection() {
  const std::vector<std::pair<int16_t, int16_t>> frames = {{1, 2}};
  // Bad RIFF magic.
  {
    std::vector<uint8_t> chunks;
    appendFmtChunk(chunks, 1, 2, 44100, 16);
    appendChunk(chunks, "data", pcm16Stereo(frames));
    std::vector<uint8_t> bytes = makeWav(chunks);
    bytes[3] = 'X';  // "RIFX"
    expectInvalidWav(bytes, false);
  }
  // Unsupported format tag (6 = mu-law) at 8 bits.
  {
    std::vector<uint8_t> chunks;
    appendFmtChunk(chunks, 6, 1, 44100, 8);
    appendChunk(chunks, "data", std::vector<uint8_t>{1, 2});
    expectInvalidWav(makeWav(chunks), false);
  }
  // Three channels.
  {
    std::vector<uint8_t> chunks;
    appendFmtChunk(chunks, 1, 3, 44100, 16);
    appendChunk(chunks, "data", pcm16Stereo(frames));
    expectInvalidWav(makeWav(chunks), false);
  }
  // Sample rate below the supported range.
  {
    std::vector<uint8_t> chunks;
    appendFmtChunk(chunks, 1, 2, 1000, 16);
    appendChunk(chunks, "data", pcm16Stereo(frames));
    expectInvalidWav(makeWav(chunks), false);
  }
  // 8-bit PCM is not a supported subformat.
  {
    std::vector<uint8_t> chunks;
    appendFmtChunk(chunks, 1, 2, 44100, 8);
    appendChunk(chunks, "data", std::vector<uint8_t>{1, 2, 3, 4});
    expectInvalidWav(makeWav(chunks), false);
  }
  // Extensible chunk with a corrupted subformat GUID tail.
  {
    // Build a fmt chunk, then corrupt the last byte of its subformat GUID.
    std::vector<uint8_t> bad;
    appendFmtChunk(bad, 0xFFFE, 2, 44100, 16, 1);
    bad[bad.size() - 1] ^= 0xFF;
    std::vector<uint8_t> badChunks = bad;
    appendChunk(badChunks, "data", pcm16Stereo(frames));
    expectInvalidWav(makeWav(badChunks), false);
  }
  // Data chunk before any fmt chunk.
  {
    std::vector<uint8_t> chunks;
    appendChunk(chunks, "data", pcm16Stereo(frames));
    appendFmtChunk(chunks, 1, 2, 44100, 16);
    expectInvalidWav(makeWav(chunks), false);
  }
  // Truncated RIFF header, rejected once the stream finishes.
  expectInvalidWav(std::vector<uint8_t>{'R', 'I', 'F', 'F'}, true);
  std::puts("wavInvalidRejection: ok");
}

std::vector<uint8_t> l16Stereo(const std::vector<std::pair<int16_t, int16_t>>& frames) {
  std::vector<uint8_t> out;
  const auto putBe = [&out](int16_t v) {
    const uint16_t bits = static_cast<uint16_t>(v);
    out.push_back(static_cast<uint8_t>((bits >> 8) & 0xFF));
    out.push_back(static_cast<uint8_t>(bits & 0xFF));
  };
  for (const auto& f : frames) {
    putBe(f.first);
    putBe(f.second);
  }
  return out;
}

std::vector<uint8_t> l16Mono(const std::vector<int16_t>& samples) {
  std::vector<uint8_t> out;
  for (const int16_t v : samples) {
    const uint16_t bits = static_cast<uint16_t>(v);
    out.push_back(static_cast<uint8_t>((bits >> 8) & 0xFF));
    out.push_back(static_cast<uint8_t>(bits & 0xFF));
  }
  return out;
}

void l16StereoTest(std::size_t chunkSize) {
  const std::vector<std::pair<int16_t, int16_t>> frames = {
      {0, 0}, {1000, -1000}, {32767, -32768}, {-32768, 32767}, {222, -333}};
  StreamingAudio d("audio/L16;rate=44100;channels=2");
  assert(d.ready() && d.rate() == 44100 && d.channels() == 2);
  pushChunked(d, l16Stereo(frames), chunkSize);
  expectStereo(drainAll(d), frames);
}

void l16MonoTest() {
  const std::vector<int16_t> samples = {9, -99, 999, -32768, 32767};
  StreamingAudio d("Audio/L16;RATE=48000;CHANNELS=1");
  assert(d.ready() && d.rate() == 48000 && d.channels() == 1);
  pushChunked(d, l16Mono(samples), 3);  // 2-byte frames split across pushes
  std::vector<std::pair<int16_t, int16_t>> expected;
  for (const int16_t s : samples) expected.emplace_back(s, s);
  expectStereo(drainAll(d), expected);
}

void l16ViaProtocolInfo() {
  const std::vector<int16_t> samples = {77, -88};
  StreamingAudio d("application/octet-stream",
                   "http-get:*:audio/L16;rate=22050;channels=1:*");
  assert(d.format() == StreamFormat::L16);
  assert(d.rate() == 22050 && d.channels() == 1);
  pushChunked(d, l16Mono(samples), 3);
  expectStereo(drainAll(d), {{77, 77}, {-88, -88}});
}

void l16TrailingByte() {
  const std::vector<std::pair<int16_t, int16_t>> frames = {{1, 2}, {3, 4}};
  std::vector<uint8_t> bytes = l16Stereo(frames);
  bytes.push_back(0xAB);  // half a frame, dropped at finish()
  StreamingAudio d("audio/L16;rate=44100;channels=2");
  pushChunked(d, bytes, 3);
  expectStereo(drainAll(d), frames);
  assert(!d.failed());
  std::puts("l16: ok");
}

// A 10-byte ID3v2 header claiming `payloadSize` bytes of tag body.
std::vector<uint8_t> makeId3Header(size_t payloadSize) {
  std::vector<uint8_t> out = {'I', 'D', '3', 3, 0, 0, 0, 0, 0, 0};
  out[6] = static_cast<uint8_t>((payloadSize >> 21) & 0x7F);
  out[7] = static_cast<uint8_t>((payloadSize >> 14) & 0x7F);
  out[8] = static_cast<uint8_t>((payloadSize >> 7) & 0x7F);
  out[9] = static_cast<uint8_t>(payloadSize & 0x7F);
  return out;
}

// A synthetic ID3v2 tag of exactly `totalSize` bytes (header + zero filler).
std::vector<uint8_t> makeId3Tag(size_t totalSize) {
  assert(totalSize >= 10);
  std::vector<uint8_t> out = makeId3Header(totalSize - 10);
  out.insert(out.end(), totalSize - 10, uint8_t(0));
  return out;
}

void mp3FailurePropagation() {
  // (i) Over-budget garbage fed as MP3 fails cleanly and propagates.
  {
    StreamingAudio d("audio/mpeg");
    const std::vector<uint8_t> garbage(512 * 1024, uint8_t(0));  // no frame-sync bytes
    size_t fed = 0;
    for (size_t off = 0; off < garbage.size() && !d.failed();) {
      const size_t n = std::min<size_t>(65536, garbage.size() - off);
      d.push(garbage.data() + off, n);
      fed += n;
      off += n;
    }
    assert(d.failed());
    assert(fed < garbage.size());  // bounded: rejected before all input was consumed
    assert(!d.ready());
    int16_t out[4] = {};
    assert(d.read(out, 4) == 0);
  }
  // (ii) An oversized (>4 MiB) ID3v2 header, sniffed as MP3, fails at once.
  {
    StreamingAudio d;
    const std::vector<uint8_t> header = makeId3Header(5 * 1024 * 1024);
    d.push(header.data(), header.size());
    assert(d.failed());
    assert(!d.ready());
  }
  // Small garbage is under budget until finish(), then fails and propagates.
  {
    StreamingAudio d("audio/mpeg");
    const char junk[] = "this is not mp3 at all, nope nope";
    d.push(reinterpret_cast<const uint8_t*>(junk), sizeof(junk) - 1);
    assert(!d.failed());
    assert(drainAll(d).empty());
    assert(d.failed());
    assert(!d.ready());
  }
  std::puts("mp3FailurePropagation: ok");
}

struct Mp3Stats {
  std::size_t frames = 0;
  int peak = 0;
};

Mp3Stats drainMp3(StreamingAudio& d) {
  Mp3Stats stats;
  int16_t out[137 * 2] = {};
  for (std::size_t guard = 0;; ++guard) {
    assert(guard < 10000000);
    const std::size_t n = d.read(out, 137);
    if (n == 0) break;
    stats.frames += n;
    for (std::size_t i = 0; i < n * 2; ++i) {
      int v = out[i];
      if (v < 0) v = -v;
      if (v > stats.peak) stats.peak = v;
    }
  }
  return stats;
}

void mp3FileTest(const std::string& path) {
  std::vector<uint8_t> bytes;
  if (!readFile(path, bytes)) {
    std::printf("skipping MP3 file test: no MP3 asset at %s\n", path.c_str());
    return;
  }
  assert(bytes.size() > 4096);
  Mp3Stats hinted;
  {
    StreamingAudio d("audio/mpeg");
    // Production-sized bursts: the callback MP3 decoder drops partial frames
    // at underrun boundaries, as in streaming_mp3_test.
    pushChunked(d, bytes, 65536);
    assert(d.ready() && d.rate() > 0);
    assert(d.channels() == 1 || d.channels() == 2);
    d.finish();
    hinted = drainMp3(d);
  }
  Mp3Stats sniffed;
  {
    StreamingAudio d;  // no hint: format sniffed from the first bytes
    pushChunked(d, bytes, 65536);
    assert(d.format() == StreamFormat::Mp3);
    assert(d.ready());
    d.finish();
    sniffed = drainMp3(d);
  }
  // (iii) The same MP3 behind a ~300 KiB synthetic ID3v2 tag still decodes
  // (replace any existing ID3v2 header so Xing/LAME gapless metadata stays intact).
  Mp3Stats prefixed;
  {
    size_t bodyOff = 0;
    if (bytes.size() >= 10 && std::memcmp(bytes.data(), "ID3", 3) == 0) {
      const size_t sz = (size_t(bytes[6] & 0x7F) << 21) | (size_t(bytes[7] & 0x7F) << 14) |
                        (size_t(bytes[8] & 0x7F) << 7) | size_t(bytes[9] & 0x7F);
      const size_t total = 10 + sz + ((bytes[5] & 0x10) ? 10 : 0);
      if (total <= bytes.size()) bodyOff = total;
    }
    std::vector<uint8_t> withTag = makeId3Tag(300 * 1024);
    withTag.insert(withTag.end(), bytes.begin() + static_cast<std::ptrdiff_t>(bodyOff), bytes.end());
    StreamingAudio d("audio/mpeg");
    pushChunked(d, withTag, 65536);
    assert(d.ready() && !d.failed() && d.rate() > 0);
    d.finish();
    assert(!d.failed());
    prefixed = drainMp3(d);
  }
  assert(prefixed.frames > 0 && prefixed.peak > 0);
  assert(std::abs(double(prefixed.frames) - double(hinted.frames)) / double(hinted.frames) <
         0.01);
  assert(hinted.frames > 0 && hinted.peak > 0);
  assert(sniffed.frames > 0 && sniffed.peak > 0);
  const double drift =
      std::abs(double(sniffed.frames) - double(hinted.frames)) / double(hinted.frames);
  assert(drift < 0.01);
  std::printf("mp3FileTest: %zu frames, peak %d\n", hinted.frames, hinted.peak);
}

}  // namespace

int main(int argc, char** argv) {
  hintSelection();
  garbageFallback();
  mp3FailurePropagation();
  wav16Stereo();
  wav16Mono();
  wav24Stereo();
  wavFloatStereo();
  wavExtraChunks();
  wavExtensible();
  wavChunkedFeeding(1, true);
  wavChunkedFeeding(7, true);
  wavChunkedFeeding(1, false);  // magic sniff without a Content-Type
  wavChunkedFeeding(7, false);
  std::puts("wavChunkedFeeding (1-byte, 7-byte, sniffed): ok");
  wavStreamingSize();
  wavInvalidRejection();
  l16StereoTest(1);
  l16StereoTest(3);
  l16MonoTest();
  l16ViaProtocolInfo();
  l16TrailingByte();
  mp3FileTest(mp3AssetPath(argc, argv));
  std::puts("all tests passed");
  return 0;
}
