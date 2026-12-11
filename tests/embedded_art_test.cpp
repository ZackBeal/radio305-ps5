// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 ZackBeal
// Embedded cover pictures from hand-built tags: ID3v2.3 APIC (another picture first, the front
// cover wins), ID3v2.4 with a data length indicator and frame unsynchronisation, ID3v2.2 PIC,
// UTF-16 descriptions, FLAC PICTURE blocks, files on disk (MP3 and FLAC), broken sizes.
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

#include "source/embedded_art.hpp"

using namespace sr;
static int g_fail = 0;
#define CHECK(c) \
  do { if (!(c)) { std::fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); ++g_fail; } } while (0)

namespace {
using B = std::vector<uint8_t>;
void be32(B& b, uint32_t v) { for (int s = 24; s >= 0; s -= 8) b.push_back(uint8_t(v >> s)); }
void ss32(B& b, uint32_t v) { for (int s = 21; s >= 0; s -= 7) b.push_back(uint8_t((v >> s) & 0x7F)); }
void add(B& b, const B& x) { b.insert(b.end(), x.begin(), x.end()); }
void str(B& b, const char* s, bool nul = true) { b.insert(b.end(), s, s + std::strlen(s) + (nul ? 1 : 0)); }
B tag(uint8_t ver, uint8_t flags, const B& frames) {
  B t{'I', 'D', '3', ver, 0, flags};
  ss32(t, uint32_t(frames.size()));
  add(t, frames);
  return t;
}
B frame(const char* id, const B& body, uint8_t ver, uint8_t fmt = 0) {
  B f;
  str(f, id, false);
  if (ver == 4) ss32(f, uint32_t(body.size()));
  else be32(f, uint32_t(body.size()));
  f.push_back(0), f.push_back(fmt);
  add(f, body);
  return f;
}
B apic(uint8_t type, const B& data, uint8_t enc = 0) {
  B b{enc};
  str(b, "image/jpeg");
  b.push_back(type);
  if (enc == 1) b.insert(b.end(), {0xFF, 0xFE, 'c', 0, 0, 0});  // UTF-16 "c" + terminator
  else str(b, "cover");
  add(b, data);
  return b;
}
const B kJpg{0xFF, 0xD8, 0xFF, 0x00, 0xE0, 1, 2, 3, 0xFF, 0xD9};  // contains FF 00 (unsync matters)
const B kOther{9, 9, 9, 9};
}  // namespace

int main() {
  B img;
  {  // v2.3: a back cover first, then the front cover; a title frame in between
    B fr;
    add(fr, frame("APIC", apic(4, kOther), 3));
    B tit{0};
    str(tit, "Title", false);
    add(fr, frame("TIT2", tit, 3));
    add(fr, frame("APIC", apic(3, kJpg, 1), 3));
    const B t = tag(3, 0, fr);
    CHECK(id3Picture(t.data(), t.size(), img) && img == kJpg);
  }
  {  // only a non-front picture: that one
    const B t = tag(3, 0, frame("APIC", apic(0, kOther), 3));
    CHECK(id3Picture(t.data(), t.size(), img) && img == kOther);
  }
  {  // v2.4: data length indicator + unsynchronised frame
    B body;
    const B a = apic(3, kJpg);
    ss32(body, uint32_t(a.size()));
    for (size_t i = 0; i < a.size(); ++i) {
      body.push_back(a[i]);
      if (a[i] == 0xFF) body.push_back(0);
    }
    const B t = tag(4, 0, frame("APIC", body, 4, 0x03));
    CHECK(id3Picture(t.data(), t.size(), img) && img == kJpg);
  }
  {  // v2.4 compressed: skipped
    const B t = tag(4, 0, frame("APIC", apic(3, kJpg), 4, 0x08));
    CHECK(!id3Picture(t.data(), t.size(), img));
  }
  {  // v2.2 PIC
    B b{0, 'J', 'P', 'G', 3};
    str(b, "");
    add(b, kJpg);
    B f{'P', 'I', 'C', 0, 0, uint8_t(b.size())};
    add(f, b);
    const B t = tag(2, 0, f);
    CHECK(id3Picture(t.data(), t.size(), img) && img == kJpg);
  }
  {  // a frame size past the tag: nothing, no overread
    B f = frame("APIC", apic(3, kJpg), 3);
    f[7] = 0xFF;
    const B t = tag(3, 0, f);
    CHECK(!id3Picture(t.data(), t.size(), img));
  }
  auto flac = [&](bool withPic) {
    B b{'f', 'L', 'a', 'C', 0x00, 0, 0, 34};  // STREAMINFO
    b.resize(b.size() + 34);
    B vc{4, 0, 0, 4, 1, 2, 3, 4};  // a VORBIS_COMMENT stand-in (4 bytes)
    vc[0] = withPic ? 4 : 0x84;
    add(b, vc);
    if (withPic) {
      B p;
      be32(p, 3), be32(p, 10);
      str(p, "image/jpeg", false);
      be32(p, 0);
      for (int i = 0; i < 4; ++i) be32(p, 0);
      be32(p, uint32_t(kJpg.size()));
      add(p, kJpg);
      b.push_back(0x86), b.push_back(0), b.push_back(uint8_t(p.size() >> 8)), b.push_back(uint8_t(p.size()));
      add(b, p);
    }
    for (int i = 0; i < 64; ++i) b.push_back(0xAA);  // "audio"
    return b;
  };
  {
    const B f = flac(true);
    CHECK(flacPicture(f.data(), f.size(), img) && img == kJpg);
    const B g = flac(false);
    CHECK(!flacPicture(g.data(), g.size(), img));
  }
  {  // from files
    B fr;
    add(fr, frame("APIC", apic(3, kJpg), 3));
    B mp3 = tag(3, 0, fr);
    for (int i = 0; i < 256; ++i) mp3.push_back(0xFF);  // "audio"
    const std::string a = "embedded_art_test.mp3", c = "embedded_art_test.flac";
    auto put = [](const std::string& p, const B& b) {
      FILE* f = std::fopen(p.c_str(), "wb");
      std::fwrite(b.data(), 1, b.size(), f);
      std::fclose(f);
    };
    put(a, mp3), put(c, flac(true));
    CHECK(readEmbeddedPicture(a, img) && img == kJpg);
    CHECK(readEmbeddedPicture(c, img) && img == kJpg);
    put(c, flac(false));
    CHECK(!readEmbeddedPicture(c, img));
    CHECK(!readEmbeddedPicture("no such file", img));
    std::remove(a.c_str()), std::remove(c.c_str());
  }
  std::printf("%s (%d failure(s))\n", g_fail ? "FAILED" : "ok", g_fail);
  return g_fail ? 1 : 0;
}
