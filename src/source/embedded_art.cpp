// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 ZackBeal
#include "embedded_art.hpp"

#include <algorithm>
#include <cstdio>
#include <cstring>

namespace sr {

namespace {
uint32_t be32(const uint8_t* p) { return uint32_t(p[0]) << 24 | uint32_t(p[1]) << 16 | uint32_t(p[2]) << 8 | p[3]; }
uint32_t syncsafe(const uint8_t* p) { return uint32_t(p[0] & 0x7F) << 21 | uint32_t(p[1] & 0x7F) << 14 | uint32_t(p[2] & 0x7F) << 7 | (p[3] & 0x7F); }
// ID3 unsynchronisation: every 0xFF 0x00 was written for a 0xFF.
std::vector<uint8_t> unsync(const uint8_t* p, size_t n) {
  std::vector<uint8_t> o;
  o.reserve(n);
  for (size_t i = 0; i < n; ++i) {
    o.push_back(p[i]);
    if (p[i] == 0xFF && i + 1 < n && p[i + 1] == 0) ++i;
  }
  return o;
}
// The end of a description string (its terminator included) in text encoding `enc`.
size_t skipText(const uint8_t* p, size_t n, size_t o, uint8_t enc) {
  if (enc == 1 || enc == 2) {  // UTF-16: a 00 00 pair on a character boundary
    for (size_t i = o; i + 1 < n; i += 2)
      if (!p[i] && !p[i + 1]) return i + 2;
    return n;
  }
  for (size_t i = o; i < n; ++i)
    if (!p[i]) return i + 1;
  return n;
}
// Keeps the front cover (type 3) over any other; returns true once a front cover is in.
bool offer(const uint8_t* d, size_t n, uint8_t type, std::vector<uint8_t>& image, bool& front) {
  if (!n || n > kMaxEmbeddedPicture || front) return front;
  if (type == 3 || image.empty()) image.assign(d, d + n), front = type == 3;
  return front;
}
}  // namespace

bool id3Picture(const uint8_t* tag, size_t n, std::vector<uint8_t>& image) {
  image.clear();
  if (n < 10 || std::memcmp(tag, "ID3", 3)) return false;
  const uint8_t ver = tag[3], flags = tag[5];
  if (ver < 2 || ver > 4) return false;
  size_t end = std::min(n, 10 + size_t(syncsafe(tag + 6)));
  std::vector<uint8_t> body;
  if (flags & 0x80 && ver < 4) body = unsync(tag + 10, end - 10);  // whole-tag unsynchronisation (v2.2 / v2.3)
  else body.assign(tag + 10, tag + end);
  const uint8_t* p = body.data();
  const size_t m = body.size();
  size_t o = 0;
  if (flags & 0x40 && ver >= 3 && m >= 4) {  // extended header
    const uint32_t es = ver == 4 ? syncsafe(p) : be32(p);
    o = ver == 4 ? es : size_t(es) + 4;
  }
  const size_t hdr = ver == 2 ? 6 : 10;
  bool front = false;
  for (int frames = 0; frames < 1024 && o + hdr <= m && p[o]; ++frames) {
    const uint8_t* f = p + o;
    size_t sz;
    uint8_t fmt = 0;
    if (ver == 2) sz = size_t(f[3]) << 16 | size_t(f[4]) << 8 | f[5];
    else sz = ver == 4 ? syncsafe(f + 4) : be32(f + 4), fmt = f[9];
    o += hdr;
    if (sz > m - o) break;
    const bool pic = ver == 2 ? !std::memcmp(f, "PIC", 3) : !std::memcmp(f, "APIC", 4);
    if (pic) {
      std::vector<uint8_t> fb(p + o, p + o + sz);
      bool skip = false;
      if (ver == 4) {
        skip = fmt & 0x0C;  // compressed / encrypted
        if (fmt & 0x01 && fb.size() >= 4) fb.erase(fb.begin(), fb.begin() + 4);  // data length indicator
        if (fmt & 0x02) fb = unsync(fb.data(), fb.size());
      } else if (ver == 3) {
        skip = fmt & 0xC0;                              // compressed / encrypted
        if (fmt & 0x20 && !fb.empty()) fb.erase(fb.begin());  // group id
      }
      const uint8_t* d = fb.data();
      const size_t k = fb.size();
      if (!skip && k > 2) {
        const uint8_t enc = d[0];
        size_t q;
        if (ver == 2) q = 4;  // enc, 3-letter format
        else q = skipText(d, k, 1, 0);  // MIME type, always Latin-1
        if (q < k) {
          const uint8_t type = d[q];
          q = skipText(d, k, q + 1, enc);
          if (q < k && offer(d + q, k - q, type, image, front)) return true;
        }
      }
    }
    o += sz;
  }
  return !image.empty();
}

bool flacPicture(const uint8_t* p, size_t n, std::vector<uint8_t>& image) {
  image.clear();
  if (n < 4 || std::memcmp(p, "fLaC", 4)) return false;
  bool front = false;
  for (size_t o = 4; o + 4 <= n;) {
    const bool last = p[o] & 0x80;
    const uint8_t type = p[o] & 0x7F;
    const size_t len = size_t(p[o + 1]) << 16 | size_t(p[o + 2]) << 8 | p[o + 3];
    o += 4;
    if (len > n - o) break;
    if (type == 6 && len >= 32) {
      const uint8_t* b = p + o;
      size_t q = 0;
      const uint32_t ptype = be32(b);
      const uint32_t mime = be32(b + 4);
      q = 8 + size_t(mime);
      if (q + 4 <= len) {
        q += 4 + size_t(be32(b + q));  // description
        if (q + 20 <= len) {
          const size_t dl = be32(b + q + 16);
          q += 20;
          if (dl <= len - q && offer(b + q, dl, uint8_t(ptype), image, front)) return true;
        }
      }
    }
    o += len;
    if (last) break;
  }
  return !image.empty();
}

bool readEmbeddedPicture(const std::string& path, std::vector<uint8_t>& image) {
  image.clear();
  FILE* f = std::fopen(path.c_str(), "rb");
  if (!f) return false;
  uint8_t h[10];
  bool ok = false;
  if (std::fread(h, 1, 10, f) == 10) {
    std::vector<uint8_t> buf;
    if (!std::memcmp(h, "ID3", 3)) {  // the tag: header + syncsafe size (+ footer, not needed)
      const size_t sz = 10 + size_t(syncsafe(h + 6));
      if (sz <= kMaxEmbeddedPicture + (1u << 20)) {
        buf.resize(sz);
        std::memcpy(buf.data(), h, 10);
        ok = std::fread(buf.data() + 10, 1, sz - 10, f) == sz - 10 && id3Picture(buf.data(), sz, image);
      }
    } else if (!std::memcmp(h, "fLaC", 4)) {  // metadata blocks up to the last one, block by block
      buf.assign(h, h + 4);
      long at = 4;
      for (int blocks = 0; blocks < 128; ++blocks) {
        uint8_t bh[4];
        if (std::fseek(f, at, SEEK_SET) || std::fread(bh, 1, 4, f) != 4) break;
        const size_t len = size_t(bh[1]) << 16 | size_t(bh[2]) << 8 | bh[3];
        const bool last = bh[0] & 0x80, pic = (bh[0] & 0x7F) == 6;
        buf.insert(buf.end(), bh, bh + 4);
        if (pic && len <= kMaxEmbeddedPicture + 4096) {  // only pictures are read in; the rest is skipped
          const size_t o = buf.size();
          buf.resize(o + len);
          if (std::fread(buf.data() + o, 1, len, f) != len) break;
        } else {
          buf[buf.size() - 3] = buf[buf.size() - 2] = buf[buf.size() - 1] = 0;  // an empty stand-in
        }
        at += 4 + long(len);
        if (last) break;  // (its header, copied above, keeps the "last" bit)
      }
      ok = flacPicture(buf.data(), buf.size(), image);
    }
  }
  std::fclose(f);
  return ok;
}

}  // namespace sr
