// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 ZackBeal
#include "audio_decoder.hpp"

#include <cstdio>
#include <cstring>
#include <vector>

#include "../third_party/dr_flac.h"
#include "../third_party/dr_mp3.h"
#include "../third_party/dr_wav.h"
#define STB_VORBIS_HEADER_ONLY
#include "../third_party/stb_vorbis.c"

namespace sr {

namespace {

std::string lower(std::string s) {
  for (auto& c : s)
    if (c >= 'A' && c <= 'Z') c = char(c - 'A' + 'a');
  return s;
}
std::string extOf(const std::string& path) {
  const size_t d = path.rfind('.'), s = path.rfind('/');
  if (d == std::string::npos || (s != std::string::npos && d < s)) return "";
  return lower(path.substr(d + 1));
}

void putUtf8(std::string& o, uint32_t c) {
  if (c < 0x80) {
    o += char(c);
  } else if (c < 0x800) {
    o += char(0xC0 | (c >> 6)), o += char(0x80 | (c & 0x3F));
  } else if (c < 0x10000) {
    o += char(0xE0 | (c >> 12)), o += char(0x80 | ((c >> 6) & 0x3F)), o += char(0x80 | (c & 0x3F));
  } else {
    o += char(0xF0 | (c >> 18)), o += char(0x80 | ((c >> 12) & 0x3F)), o += char(0x80 | ((c >> 6) & 0x3F)),
        o += char(0x80 | (c & 0x3F));
  }
}
void trim(std::string& s) {
  while (!s.empty() && (s.back() == ' ' || s.back() == '\0' || s.back() == '\r' || s.back() == '\n')) s.pop_back();
  size_t a = 0;
  while (a < s.size() && s[a] == ' ') ++a;
  s.erase(0, a);
}
// ID3 text frame body (encoding byte + text) -> UTF-8. Multiple values: the first.
std::string id3Text(const uint8_t* p, size_t n) {
  std::string o;
  if (!n) return o;
  const uint8_t enc = p[0];
  ++p, --n;
  if (enc == 0) {  // ISO-8859-1
    for (size_t i = 0; i < n && p[i]; ++i) putUtf8(o, p[i]);
  } else if (enc == 3) {  // UTF-8
    for (size_t i = 0; i < n && p[i]; ++i) o += char(p[i]);
  } else {  // 1: UTF-16 with BOM, 2: UTF-16BE
    bool be = enc == 2;
    size_t i = 0;
    if (enc == 1 && n >= 2) {
      if (p[0] == 0xFE && p[1] == 0xFF) be = true, i = 2;
      else if (p[0] == 0xFF && p[1] == 0xFE) be = false, i = 2;
    }
    for (; i + 1 < n; i += 2) {
      uint32_t c = be ? (uint32_t(p[i]) << 8 | p[i + 1]) : (uint32_t(p[i + 1]) << 8 | p[i]);
      if (!c) break;
      if (c >= 0xD800 && c < 0xDC00 && i + 3 < n) {
        const uint32_t d = be ? (uint32_t(p[i + 2]) << 8 | p[i + 3]) : (uint32_t(p[i + 3]) << 8 | p[i + 2]);
        if (d >= 0xDC00 && d < 0xE000) c = 0x10000 + ((c - 0xD800) << 10) + (d - 0xDC00), i += 2;
      }
      putUtf8(o, c);
    }
  }
  trim(o);
  return o;
}
uint32_t syncsafe(const uint8_t* b) {
  return uint32_t(b[0] & 0x7F) << 21 | uint32_t(b[1] & 0x7F) << 14 | uint32_t(b[2] & 0x7F) << 7 | (b[3] & 0x7F);
}

void vorbisComment(const char* c, size_t len, std::string& title, std::string& artist) {
  auto key = [&](const char* k) {
    const size_t kl = std::strlen(k);
    if (len <= kl) return false;
    for (size_t i = 0; i < kl; ++i)
      if ((c[i] | 0x20) != (k[i] | 0x20)) return false;
    return true;
  };
  if (title.empty() && key("title=")) title.assign(c + 6, len - 6);
  else if (artist.empty() && key("artist=")) artist.assign(c + 7, len - 7);
  trim(title);
  trim(artist);
}

// ---- formats ----
class Mp3 final : public AudioDecoder {
 public:
  bool open(const char* p) { return ok_ = drmp3_init_file(&d_, p, nullptr); }
  ~Mp3() override {
    if (ok_) drmp3_uninit(&d_);
  }
  uint32_t rate() const override { return d_.sampleRate; }
  uint32_t channels() const override { return d_.channels; }
  size_t read(int16_t* o, size_t n) override { return size_t(drmp3_read_pcm_frames_s16(&d_, n, o)); }
  bool seek(uint64_t f) override { return drmp3_seek_to_pcm_frame(&d_, f); }

 private:
  drmp3 d_{};
  bool ok_ = false;
};
class Flac final : public AudioDecoder {
 public:
  bool open(const char* p, bool tags) {
    d_ = drflac_open_file_with_metadata(p, tags ? &onMeta : nullptr, this, nullptr);
    return d_ != nullptr;
  }
  ~Flac() override {
    if (d_) drflac_close(d_);
  }
  uint32_t rate() const override { return d_->sampleRate; }
  uint32_t channels() const override { return d_->channels; }
  size_t read(int16_t* o, size_t n) override { return size_t(drflac_read_pcm_frames_s16(d_, n, o)); }
  bool seek(uint64_t f) override { return drflac_seek_to_pcm_frame(d_, f); }

 private:
  static void onMeta(void* ud, drflac_metadata* m) {
    if (m->type != DRFLAC_METADATA_BLOCK_TYPE_VORBIS_COMMENT) return;
    auto* self = static_cast<Flac*>(ud);
    drflac_vorbis_comment_iterator it;
    drflac_init_vorbis_comment_iterator(&it, m->data.vorbis_comment.commentCount, m->data.vorbis_comment.pComments);
    drflac_uint32 len = 0;
    while (const char* c = drflac_next_vorbis_comment(&it, &len)) vorbisComment(c, len, self->title, self->artist);
  }
  drflac* d_ = nullptr;
};
class Wav final : public AudioDecoder {
 public:
  bool open(const char* p) { return ok_ = drwav_init_file(&d_, p, nullptr); }
  ~Wav() override {
    if (ok_) drwav_uninit(&d_);
  }
  uint32_t rate() const override { return d_.sampleRate; }
  uint32_t channels() const override { return d_.channels; }
  size_t read(int16_t* o, size_t n) override { return size_t(drwav_read_pcm_frames_s16(&d_, n, o)); }
  bool seek(uint64_t f) override { return drwav_seek_to_pcm_frame(&d_, f); }

 private:
  drwav d_{};
  bool ok_ = false;
};
class Ogg final : public AudioDecoder {
 public:
  bool open(const char* p, bool tags) {
    int e = 0;
    v_ = stb_vorbis_open_filename(p, &e, nullptr);
    if (!v_) return false;
    const stb_vorbis_info i = stb_vorbis_get_info(v_);
    rate_ = i.sample_rate, ch_ = uint32_t(i.channels);
    if (tags) {
      const stb_vorbis_comment c = stb_vorbis_get_comment(v_);
      for (int k = 0; k < c.comment_list_length; ++k)
        if (c.comment_list[k]) vorbisComment(c.comment_list[k], std::strlen(c.comment_list[k]), title, artist);
    }
    return true;
  }
  ~Ogg() override {
    if (v_) stb_vorbis_close(v_);
  }
  uint32_t rate() const override { return rate_; }
  uint32_t channels() const override { return ch_; }
  size_t read(int16_t* o, size_t n) override {
    return size_t(stb_vorbis_get_samples_short_interleaved(v_, int(ch_), o, int(n * ch_)));
  }
  bool seek(uint64_t f) override { return stb_vorbis_seek(v_, unsigned(f)) != 0; }

 private:
  stb_vorbis* v_ = nullptr;
  uint32_t rate_ = 0, ch_ = 0;
};

}  // namespace

bool isAudioFile(const std::string& name) {
  const std::string e = extOf(name);
  return e == "mp3" || e == "flac" || e == "ogg" || e == "wav";
}

namespace {
// Walks ID3v2 frames through `rd(offset, buf, n) -> bytes read`, so a large cover
// picture before the title costs a seek, not a read.
template <class Reader>
void id3Walk(Reader rd, std::string& title, std::string& artist) {
  uint8_t h[10];
  if (rd(0, h, 10) != 10 || std::memcmp(h, "ID3", 3)) return;
  const uint8_t ver = h[3], flags = h[5];
  if (ver < 2 || ver > 4) return;
  const size_t end = 10 + size_t(syncsafe(h + 6));
  size_t o = 10;
  if (flags & 0x40 && ver >= 3) {  // extended header
    uint8_t e[4];
    if (rd(o, e, 4) != 4) return;
    const uint32_t es = ver == 4 ? syncsafe(e) : (uint32_t(e[0]) << 24 | e[1] << 16 | e[2] << 8 | e[3]);
    o += ver == 4 ? es : es + 4;
  }
  const size_t hdr = ver == 2 ? 6 : 10;
  uint8_t f[10];
  for (int frames = 0; frames < 512 && o + hdr <= end && (title.empty() || artist.empty()); ++frames) {
    if (rd(o, f, hdr) != hdr || !f[0]) break;
    char id[5] = {};
    size_t sz;
    if (ver == 2) {
      std::memcpy(id, f, 3);
      sz = size_t(f[3]) << 16 | f[4] << 8 | f[5];
    } else {
      std::memcpy(id, f, 4);
      sz = ver == 4 ? syncsafe(f + 4) : (size_t(f[4]) << 24 | f[5] << 16 | f[6] << 8 | f[7]);
    }
    o += hdr;
    if (sz > end - o) break;
    const bool t = title.empty() && (!std::strcmp(id, "TIT2") || !std::strcmp(id, "TT2"));
    const bool a = artist.empty() && (!std::strcmp(id, "TPE1") || !std::strcmp(id, "TP1"));
    if ((t || a) && sz <= 4096) {
      uint8_t body[4096];
      if (rd(o, body, sz) != sz) break;
      (t ? title : artist) = id3Text(body, sz);
    }
    o += sz;
  }
}
}  // namespace

void readId3(const uint8_t* p, size_t n, std::string& title, std::string& artist) {
  id3Walk(
      [&](size_t off, uint8_t* buf, size_t len) -> size_t {
        if (off >= n) return 0;
        const size_t k = len < n - off ? len : n - off;
        std::memcpy(buf, p + off, k);
        return k;
      },
      title, artist);
}

void titleFromFileName(const std::string& path, std::string& title, std::string& artist) {
  const size_t s = path.rfind('/');
  std::string base = s == std::string::npos ? path : path.substr(s + 1);
  const size_t d = base.rfind('.');
  if (d != std::string::npos && d > 0) base.resize(d);
  const size_t dash = base.find(" - ");
  if (dash != std::string::npos && dash > 0 && dash + 3 < base.size()) {
    artist = base.substr(0, dash);
    title = base.substr(dash + 3);
  } else {
    artist.clear();
    title = base;
  }
}

std::unique_ptr<AudioDecoder> AudioDecoder::open(const std::string& path, bool tags, std::string& err) {
  const std::string e = extOf(path);
  std::unique_ptr<AudioDecoder> d;
  bool ok = false;
  if (e == "mp3") {
    auto m = std::make_unique<Mp3>();
    ok = m->open(path.c_str());
    if (ok && tags) {
      if (FILE* f = std::fopen(path.c_str(), "rb")) {
        id3Walk(
            [&](size_t off, uint8_t* buf, size_t len) -> size_t {
              return std::fseek(f, long(off), SEEK_SET) ? 0 : std::fread(buf, 1, len, f);
            },
            m->title, m->artist);
        std::fclose(f);
      }
    }
    d = std::move(m);
  } else if (e == "flac") {
    auto m = std::make_unique<Flac>();
    ok = m->open(path.c_str(), tags);
    d = std::move(m);
  } else if (e == "wav") {
    auto m = std::make_unique<Wav>();
    ok = m->open(path.c_str());
    d = std::move(m);
  } else if (e == "ogg") {
    auto m = std::make_unique<Ogg>();
    ok = m->open(path.c_str(), tags);
    d = std::move(m);
  } else {
    err = "not a music file";
    return nullptr;
  }
  if (!ok || !d->rate() || !d->channels() || d->channels() > 8) {
    err = "cannot decode";
    return nullptr;
  }
  return d;
}

}  // namespace sr
