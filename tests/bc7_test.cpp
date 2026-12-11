// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 ZackBeal
// BC7 mode-6 encoder + the game's icon layout. Optional argv[2]: write an encoded 256x256 test
// icon there, for an independent decode (Pillow, scratch tool untile.py "row ps5").
#include <cmath>
#include <cstdio>
#include <cstring>
#include <set>
#include <string>
#include <vector>

#include "art/bc7.hpp"
#include "art/cover_art.hpp"
#include "platform/platform.hpp"

using namespace sr;
static int g_fail = 0;
#define CHECK(c) \
  do { if (!(c)) { std::fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); ++g_fail; } } while (0)

static double psnr(const std::vector<uint8_t>& a, const std::vector<uint8_t>& b) {
  double se = 0;
  size_t n = 0;
  for (size_t i = 0; i < a.size(); ++i)
    if (i % 4 != 3) se += (double(a[i]) - b[i]) * (double(a[i]) - b[i]), ++n;  // RGB
  return se == 0 ? 99 : 10 * std::log10(255.0 * 255.0 / (se / double(n)));
}
static std::vector<uint8_t> decodeIcon(const std::vector<uint8_t>& bc) {
  std::vector<uint8_t> out(256 * 256 * 4);
  uint8_t px[64];
  for (int by = 0; by < 64; ++by)
    for (int bx = 0; bx < 64; ++bx) {
      CHECK(bc7::decodeBlockMode6(&bc[bc7::iconBlockOffset(bx, by)], px));
      for (int y = 0; y < 4; ++y) std::memcpy(&out[(size_t(by * 4 + y) * 256 + size_t(bx * 4)) * 4], px + y * 16, 16);
    }
  return out;
}

int main(int argc, char** argv) {
  // layout: a bijection onto the 4096 16-byte slots, with the known anchors
  std::set<size_t> seen;
  for (int y = 0; y < 64; ++y)
    for (int x = 0; x < 64; ++x) {
      const size_t o = bc7::iconBlockOffset(x, y);
      CHECK(o % 16 == 0 && o < bc7::kIconBc7Bytes);
      seen.insert(o);
    }
  CHECK(seen.size() == 4096);
  CHECK(bc7::iconBlockOffset(0, 0) == 0);
  CHECK(bc7::iconBlockOffset(0, 1) == 16);       // index bit 0 = y0
  CHECK(bc7::iconBlockOffset(1, 0) == 4 * 16);   // bit 2 = x0
  CHECK(bc7::iconBlockOffset(16, 0) == 4096);    // next tile to the right
  CHECK(bc7::iconBlockOffset(0, 16) == 4 * 4096);  // next tile row

  // single blocks: solid colours are exact (up to 7-bit + p-bit rounding), and the anchor rule holds
  uint8_t px[64], blk[16], back[64];
  const uint8_t cols[][4] = {{0, 0, 0, 255}, {255, 255, 255, 255}, {200, 30, 90, 255}, {17, 133, 241, 128}};
  for (const auto& c : cols) {
    for (int i = 0; i < 16; ++i) std::memcpy(px + i * 4, c, 4);
    bc7::encodeBlockMode6(px, blk);
    CHECK((blk[0] & 0x7F) == 0x40);  // mode 6 (bit 7 is the first endpoint bit)
    CHECK(bc7::decodeBlockMode6(blk, back));
    for (int i = 0; i < 64; ++i) CHECK(std::abs(int(back[i]) - int(px[i])) <= 1);
  }
  for (int i = 0; i < 16; ++i)  // a two-colour block
    for (int c = 0; c < 4; ++c) px[i * 4 + c] = uint8_t(c == 3 ? 255 : (i < 8 ? 10 : 240));
  bc7::encodeBlockMode6(px, blk);
  CHECK(bc7::decodeBlockMode6(blk, back));
  for (int i = 0; i < 64; ++i) CHECK(std::abs(int(back[i]) - int(px[i])) <= 2);

  // a real picture: the test cover (decoded to 128x128 by the cover code), doubled to 256
  std::string bytes, err;
  std::vector<uint8_t> c128;
  CHECK(readFile(argc > 1 ? argv[1] : "tests/assets/cover_src.jpg", bytes));
  CHECK(decodeCover(reinterpret_cast<const uint8_t*>(bytes.data()), bytes.size(), c128, err));
  std::vector<uint8_t> img(256 * 256 * 4);
  for (int y = 0; y < 256; ++y)
    for (int x = 0; x < 256; ++x) std::memcpy(&img[(size_t(y) * 256 + size_t(x)) * 4], &c128[(size_t(y / 2) * 128 + size_t(x / 2)) * 4], 4);
  const auto bc = bc7::encodeIcon(img.data());
  CHECK(bc.size() == 65536);
  const double p = psnr(img, decodeIcon(bc));
  std::printf("cover round trip: %.1f dB\n", p);
  CHECK(p > 32);
  if (argc > 2)
    if (FILE* f = std::fopen(argv[2], "wb")) std::fwrite(bc.data(), 1, bc.size(), f), std::fclose(f);
  if (argc > 3) {  // our own decode, raw 256x256 RGBA, to compare with another decoder
    const auto dec = decodeIcon(bc);
    if (FILE* f = std::fopen(argv[3], "wb")) std::fwrite(dec.data(), 1, dec.size(), f), std::fclose(f);
  }

  if (g_fail) return std::fprintf(stderr, "%d check(s) failed\n", g_fail), 1;
  std::puts("bc7: all checks passed");
  return 0;
}
