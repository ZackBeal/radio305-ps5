// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 ZackBeal
#include "test_sources.hpp"

#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <thread>
#include <vector>

#include "../platform/platform.hpp"

namespace sr {

namespace {
// Offers `bytes` to the pipeline until accepted (or stop). Returns false on stop.
bool pushAll(PcmPipeline& pipe, const uint8_t* data, size_t bytes, const std::atomic<bool>& running,
             const std::atomic<bool>& paused, const std::atomic<bool>* restart = nullptr) {
  size_t off = 0;
  while (off < bytes) {
    if (!running) return false;
    if (restart && *restart) return true;
    if (paused) {
      std::this_thread::sleep_for(std::chrono::milliseconds(20));
      continue;
    }
    const size_t took = pipe.pushInput(data + off, bytes - off);
    off += took;
    if (!took) std::this_thread::sleep_for(std::chrono::milliseconds(5));
  }
  return true;
}
uint32_t le32(const uint8_t* p) { return p[0] | p[1] << 8 | p[2] << 16 | uint32_t(p[3]) << 24; }
uint16_t le16(const uint8_t* p) { return uint16_t(p[0] | p[1] << 8); }
}  // namespace

void ToneSource::run(PcmPipeline& pipe, const std::atomic<bool>& running) {
  std::vector<int16_t> chunk(1024 * 2);
  double phase = 0;
  while (running) {
    for (size_t i = 0; i < chunk.size() / 2; ++i) {
      chunk[i * 2] = chunk[i * 2 + 1] = static_cast<int16_t>(std::sin(phase) * 8000);
      phase += 2 * M_PI * 440.0 / kRate;
    }
    if (!pushAll(pipe, reinterpret_cast<uint8_t*>(chunk.data()), chunk.size() * 2, running, paused_))
      return;
  }
}

bool parseWav(const std::string& path, WavInfo& out, std::string& err) {
  FILE* f = std::fopen(path.c_str(), "rb");
  if (!f) { err = "cannot open " + path; return false; }
  uint8_t h[12];
  bool ok = std::fread(h, 1, 12, f) == 12 && !std::memcmp(h, "RIFF", 4) && !std::memcmp(h + 8, "WAVE", 4);
  if (!ok) err = "not a RIFF/WAVE file";
  bool haveFmt = false;
  uint16_t bits = 0;
  while (ok) {
    uint8_t ch[8];
    if (std::fread(ch, 1, 8, f) != 8) { err = "no data chunk"; ok = false; break; }
    const uint32_t size = le32(ch + 4);
    if (!std::memcmp(ch, "fmt ", 4)) {
      uint8_t fmt[16];
      if (size < 16 || std::fread(fmt, 1, 16, f) != 16) { err = "bad fmt chunk"; ok = false; break; }
      const uint16_t tag = le16(fmt);
      out.channels = le16(fmt + 2);
      out.rate = le32(fmt + 4);
      bits = le16(fmt + 14);
      if ((tag != 1 && tag != 0xFFFE) || bits != 16 || out.channels < 1 || out.channels > 2 || !out.rate) {
        err = "need 16-bit PCM, 1-2 channels (convert with: ffmpeg -i in -ar 48000 -ac 2 -c:a pcm_s16le out.wav)";
        ok = false;
        break;
      }
      haveFmt = true;
      std::fseek(f, long(size - 16 + (size & 1)), SEEK_CUR);
    } else if (!std::memcmp(ch, "data", 4)) {
      if (!haveFmt) { err = "data before fmt"; ok = false; break; }
      out.dataOffset = static_cast<uint64_t>(std::ftell(f));
      out.dataBytes = size;
      // ffmpeg writes 0xFFFFFFFF when streaming; clamp to the real file size.
      std::fseek(f, 0, SEEK_END);
      const uint64_t end = static_cast<uint64_t>(std::ftell(f));
      if (out.dataOffset + out.dataBytes > end) out.dataBytes = end - out.dataOffset;
      break;
    } else {
      std::fseek(f, long(size + (size & 1)), SEEK_CUR);
    }
  }
  std::fclose(f);
  if (ok && out.dataBytes < 4u * out.channels) { err = "empty data chunk"; ok = false; }
  return ok;
}

void WavSource::run(PcmPipeline& pipe, const std::atomic<bool>& running) {
  FILE* f = std::fopen(path_.c_str(), "rb");
  if (!f) { logf("wav: cannot open %s", path_.c_str()); return; }
  const size_t frameIn = 2u * info_.channels;
  std::vector<uint8_t> in(4096 * frameIn);
  std::vector<int16_t> stereo(4096 * 2);
  unsigned loops = 0;
  while (running) {
    std::fseek(f, long(info_.dataOffset), SEEK_SET);
    uint64_t left = info_.dataBytes - info_.dataBytes % frameIn;
    restart_ = false;
    while (running && left && !restart_) {
      const size_t want = static_cast<size_t>(std::min<uint64_t>(in.size(), left));
      const size_t got = std::fread(in.data(), 1, want, f) / frameIn;
      if (!got) break;
      left -= got * frameIn;
      for (size_t i = 0; i < got; ++i) {
        const int16_t l = static_cast<int16_t>(le16(&in[i * frameIn]));
        const int16_t r = info_.channels == 2 ? static_cast<int16_t>(le16(&in[i * frameIn + 2])) : l;
        stereo[2 * i] = l;
        stereo[2 * i + 1] = r;
      }
      if (!pushAll(pipe, reinterpret_cast<uint8_t*>(stereo.data()), got * 4, running, paused_, &restart_))
        break;
    }
    if (restart_) {
      pipe.requestFlush();
      logf("wav: restart (skip)");
    } else if (running) {
      logf("wav: loop %u", ++loops);
    }
  }
  std::fclose(f);
}

}  // namespace sr
