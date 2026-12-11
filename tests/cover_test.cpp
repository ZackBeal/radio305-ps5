// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 ZackBeal
// cover_test [image.jpg [out.rgba]]: resampler + decoder.
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <iterator>
#include <thread>
#include <vector>

#include "art/cover_art.hpp"

using namespace sr;
using namespace std::chrono_literals;

#define CHECK(c)                                                                  \
  do {                                                                            \
    if (!(c)) {                                                                   \
      std::fprintf(stderr, "CHECK failed %s:%d: %s\n", __FILE__, __LINE__, #c);   \
      std::exit(1);                                                               \
    }                                                                             \
  } while (0)

static void resample() {
  // 300x200: left 50 px red, middle 200 px split green (top) / blue (bottom), right 50 px red.
  const int w = 300, h = 200;
  std::vector<uint8_t> src(size_t(w) * h * 4);
  for (int y = 0; y < h; ++y)
    for (int x = 0; x < w; ++x) {
      uint8_t* p = &src[(size_t(y) * w + x) * 4];
      if (x < 50 || x >= 250) { p[0] = 255; p[1] = 0; p[2] = 0; }
      else if (y < 100) { p[0] = 0; p[1] = 255; p[2] = 0; }
      else { p[0] = 0; p[1] = 0; p[2] = 255; }
      p[3] = 7;
    }
  std::vector<uint8_t> out(kIconBytes);
  squareResample(src.data(), w, h, out.data(), kIconSize);
  auto px = [&](int x, int y) { return &out[(size_t(y) * kIconSize + x) * 4]; };
  // Centre crop removes the red bars entirely.
  CHECK(px(0, 0)[0] == 0 && px(0, 0)[1] == 255 && px(127, 0)[1] == 255);
  CHECK(px(0, 127)[2] == 255 && px(127, 127)[2] == 255);
  CHECK(px(64, 10)[3] == 255);  // alpha forced opaque
  // Upscale path (64 -> 128) stays in range and keeps the colour.
  std::vector<uint8_t> small(64 * 64 * 4, 200);
  squareResample(small.data(), 64, 64, out.data(), kIconSize);
  CHECK(px(5, 5)[0] == 200 && px(127, 127)[1] == 200);
  std::puts("resample: ok");
}

static void decodeFile(const char* path, const char* outPath) {
  std::ifstream f(path, std::ios::binary);
  if (!f) { std::printf("decode: %s not found, skipped\n", path); return; }
  std::vector<uint8_t> bytes((std::istreambuf_iterator<char>(f)), {});
  std::vector<uint8_t> rgba;
  std::string err;
  CHECK(decodeCover(bytes.data(), bytes.size(), rgba, err));
  CHECK(rgba.size() == kIconBytes);
  // Garbage must fail cleanly.
  std::vector<uint8_t> junk(bytes.begin(), bytes.begin() + 600);
  for (size_t i = 20; i < junk.size(); i += 3) junk[i] ^= 0x5A;
  std::vector<uint8_t> tmp;
  decodeCover(junk.data(), junk.size(), tmp, err);  // may fail or not; must not crash
  CHECK(!decodeCover(nullptr, 0, tmp, err));
  if (outPath) std::ofstream(outPath, std::ios::binary).write(reinterpret_cast<char*>(rgba.data()), rgba.size());
  std::printf("decode: %s -> 128x128 ok\n", path);
}

int main(int argc, char** argv) {
  resample();
  const char* img = argc > 1 ? argv[1] : "dist/test-assets/cover.jpg";
  decodeFile(img, argc > 2 ? argv[2] : nullptr);
  std::puts("all cover tests passed");
}
