// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 ZackBeal
#include "no_artwork.hpp"

#include <cmath>

#include "cover_art.hpp"

namespace sr {

namespace {
struct Head {
  float cx, cy;
};
// A note head: an ellipse tilted by -20 degrees.
bool inHead(const Head& h, float x, float y) {
  constexpr float c = 0.9397f, s = -0.3420f, rx = 13.0f, ry = 9.5f;
  const float dx = x - h.cx, dy = y - h.cy;
  const float u = dx * c + dy * s, v = -dx * s + dy * c;
  return (u * u) / (rx * rx) + (v * v) / (ry * ry) <= 1.0f;
}
bool inNote(float x, float y) {
  static const Head h1{44, 92}, h2{88, 82};
  if (inHead(h1, x, y) || inHead(h2, x, y)) return true;
  if (x >= 52.5f && x <= 57.0f && y >= 36.0f && y <= 90.0f) return true;  // stems
  if (x >= 96.5f && x <= 101.0f && y >= 26.0f && y <= 80.0f) return true;
  // the beam: between the stems' tops, 12 px thick, rising to the right
  if (x >= 52.5f && x <= 101.0f) {
    const float top = 34.0f + (x - 52.5f) * (24.0f - 34.0f) / (101.0f - 52.5f);
    return y >= top && y <= top + 12.0f;
  }
  return false;
}
// A speaker (the console as a Connect device, waiting): a rounded cabinet outline, a tweeter dot,
// a woofer ring with its dust cap.
bool inSpeaker(float x, float y) {
  auto inRound = [](float x, float y, float x0, float y0, float x1, float y1, float r) {
    const float cx = x < x0 + r ? x0 + r : x > x1 - r ? x1 - r : x, cy = y < y0 + r ? y0 + r : y > y1 - r ? y1 - r : y;
    return (x - cx) * (x - cx) + (y - cy) * (y - cy) <= r * r && x >= x0 && x <= x1 && y >= y0 && y <= y1;
  };
  if (inRound(x, y, 36, 18, 92, 110, 12) && !inRound(x, y, 42, 24, 86, 104, 6)) return true;  // cabinet
  const float t = (x - 64) * (x - 64) + (y - 44) * (y - 44), w = (x - 64) * (x - 64) + (y - 78) * (y - 78);
  return t <= 7.5f * 7.5f || (w <= 18.0f * 18.0f && w >= 12.0f * 12.0f) || w <= 5.0f * 5.0f;
}
std::vector<uint8_t> draw(bool (*inside)(float, float)) {
  std::vector<uint8_t> px(kIconBytes);
  constexpr int kSub = 4;  // 4x4 samples per pixel: smooth edges
  for (int y = 0; y < kIconSize; ++y)
    for (int x = 0; x < kIconSize; ++x) {
      int hit = 0;
      for (int sy = 0; sy < kSub; ++sy)
        for (int sx = 0; sx < kSub; ++sx)
          hit += inside(float(x) + (float(sx) + 0.5f) / kSub, float(y) + (float(sy) + 0.5f) / kSub);
      // background: light grey, darker towards the bottom and the corners
      const float fx = (float(x) - 64.0f) / 64.0f, fy = (float(y) - 64.0f) / 64.0f;
      const float bg = 238.0f - 26.0f * (float(y) / 127.0f) - 10.0f * (fx * fx + fy * fy);
      const float a = float(hit) / float(kSub * kSub), ink = 158.0f;
      const auto v = uint8_t(std::lround(bg * (1.0f - a) + ink * a));
      uint8_t* p = &px[(size_t(y) * kIconSize + size_t(x)) * 4];
      p[0] = p[1] = p[2] = v, p[3] = 255;
    }
  return px;
}
}  // namespace

const std::vector<uint8_t>& noArtworkPicture() {
  static const std::vector<uint8_t> px = draw(inNote);
  return px;
}

const std::vector<uint8_t>& idlePicture() {
  static const std::vector<uint8_t> px = draw(inSpeaker);
  return px;
}

}  // namespace sr
