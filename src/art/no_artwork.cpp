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
std::vector<uint8_t> draw() {
  std::vector<uint8_t> px(kIconBytes);
  constexpr int kSub = 4;  // 4x4 samples per pixel: smooth edges
  for (int y = 0; y < kIconSize; ++y)
    for (int x = 0; x < kIconSize; ++x) {
      int hit = 0;
      for (int sy = 0; sy < kSub; ++sy)
        for (int sx = 0; sx < kSub; ++sx)
          hit += inNote(float(x) + (float(sx) + 0.5f) / kSub, float(y) + (float(sy) + 0.5f) / kSub);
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
  static const std::vector<uint8_t> px = draw();
  return px;
}

}  // namespace sr
