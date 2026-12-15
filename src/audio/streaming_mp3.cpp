// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 ZackBeal
#include "streaming_mp3.hpp"

#include <algorithm>
#include <cstring>
#include <vector>

// Declarations only: the implementation is linked from src/source/decoders_impl.c.
#if defined(__clang__) || defined(__GNUC__)
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wunused-parameter"
#pragma GCC diagnostic ignored "-Wsign-compare"
#endif
#include "third_party/dr_mp3.h"
#if defined(__clang__) || defined(__GNUC__)
#pragma GCC diagnostic pop
#endif

namespace sr::audio {

struct StreamingMp3::Impl {
  // dr_mp3 read callback: copy from the push buffer at the cursor. A short
  // return means "nothing more right now" (underrun) or end of stream;
  // dr_mp3 treats it as end-of-data for this attempt, and read() re-arming
  // (below) lets later pushes resume decoding.
  static size_t onRead(void* userData, void* out, size_t bytesToRead) {
    auto* self = static_cast<Impl*>(userData);
    if (!self || !out || bytesToRead == 0) return 0;
    const size_t avail = self->buf_.size() - self->cursor_;
    const size_t n = std::min(avail, bytesToRead);
    if (n > 0) {
      std::memcpy(out, self->buf_.data() + self->cursor_, n);
      self->cursor_ += n;
    }
    return n;
  }

  // Seek callback, used by drmp3_init only: to rewind to 0 after peeking at
  // the first 10 bytes, and to skip an ID3v2 tag. Seeking into data that has
  // not been pushed yet fails (init is retried after the next push()); the
  // SEEK_END form is never used because no tell callback is passed, so
  // dr_mp3 never clamps the stream length to what has arrived so far.
  static drmp3_bool32 onSeek(void* userData, int offset, drmp3_seek_origin origin) {
    auto* self = static_cast<Impl*>(userData);
    if (!self) return DRMP3_FALSE;
    int64_t absPos = 0;
    if (origin == DRMP3_SEEK_SET) {
      absPos = offset;
    } else if (origin == DRMP3_SEEK_CUR) {
      absPos = int64_t(self->base_ + self->cursor_) + offset;
    } else {
      return DRMP3_FALSE;
    }
    if (absPos < int64_t(self->base_)) return DRMP3_FALSE;  // before the retained buffer
    const size_t pos = size_t(absPos - int64_t(self->base_));
    if (pos > self->buf_.size()) return DRMP3_FALSE;  // not pushed yet; retry init later
    self->cursor_ = pos;
    return DRMP3_TRUE;
  }

  // drmp3_init needs the ID3v2 header (if any) plus one whole MP3 frame, so
  // it can fail simply because not enough bytes have been pushed yet. Every
  // attempt starts by rewinding our cursor; drmp3_init zeroes its own state
  // and frees its scratch buffer on the way out, so retrying is safe.
  bool ensureInit() {
    if (failed_) return false;
    if (inited_) return true;
    cursor_ = 0;  // buffer still holds the stream from its start (no compaction before init)
    const drmp3_bool32 ok = drmp3_init(&mp3_, &Impl::onRead, &Impl::onSeek, nullptr, nullptr, this, nullptr);
    if (!ok) return false;
    inited_ = true;
    return true;
  }

  static constexpr size_t kMaxId3TagBytes = 4 * 1024 * 1024;
  static constexpr size_t kPreInitSearchBytes = 256 * 1024;

  // If the buffered stream starts with a well-formed ID3v2 header, returns
  // true and sets tagSize to 10 + synchsafe size (+10 for a footer). A
  // partial (<10 bytes) or ill-formed header is not an ID3v2 tag (size 0).
  bool leadingId3TagSize(size_t& tagSize) const {
    tagSize = 0;
    if (buf_.size() < 10) return false;
    if (std::memcmp(buf_.data(), "ID3", 3) != 0) return false;
    if (buf_[3] >= 0xFF || buf_[4] >= 0xFF) return false;  // version bytes
    if (buf_[6] >= 0x80 || buf_[7] >= 0x80 || buf_[8] >= 0x80 || buf_[9] >= 0x80) return false;
    const size_t synchsafe = (size_t(buf_[6]) << 21) | (size_t(buf_[7]) << 14) |
                             (size_t(buf_[8]) << 7) | size_t(buf_[9]);
    tagSize = 10 + synchsafe + ((buf_[5] & 0x10) ? 10 : 0);
    return true;
  }

  void markFailed() {
    failed_ = true;
    buf_.clear();
    cursor_ = 0;
  }

  // Drop bytes dr_mp3 has already copied out of our buffer. Only after a
  // successful init, when dr_mp3 no longer seeks (it only seeks during init).
  void compact() {
    if (!inited_ || cursor_ == 0) return;
    if (cursor_ != buf_.size() && cursor_ < 65536) return;
    buf_.erase(buf_.begin(), buf_.begin() + static_cast<std::ptrdiff_t>(cursor_));
    base_ += cursor_;
    cursor_ = 0;
  }

  std::vector<uint8_t> buf_;
  size_t cursor_ = 0;  // read cursor into buf_
  size_t base_ = 0;    // absolute stream offset of buf_[0]
  bool finished_ = false;
  bool inited_ = false;
  bool failed_ = false;
  drmp3 mp3_{};
};

StreamingMp3::StreamingMp3() : impl_(std::make_unique<Impl>()) {}

StreamingMp3::~StreamingMp3() {
  if (impl_ && impl_->inited_) drmp3_uninit(&impl_->mp3_);
}

bool StreamingMp3::push(const void* data, size_t size) {
  if (size == 0) return true;
  if (!data) return false;
  if (impl_->failed_) return false;
  try {
    const auto* p = static_cast<const uint8_t*>(data);
    impl_->buf_.insert(impl_->buf_.end(), p, p + size);
  } catch (...) {
    impl_->markFailed();
    return false;  // allocation failure
  }
  if (!impl_->inited_) {
    size_t id3TagSize = 0;
    const bool hasId3 = impl_->leadingId3TagSize(id3TagSize);
    if (hasId3 && id3TagSize > Impl::kMaxId3TagBytes) {
      impl_->markFailed();
      return false;
    }
    const size_t budget = (hasId3 ? id3TagSize : 0) + Impl::kPreInitSearchBytes;
    // Past the budget, one init attempt decides: a synced frame inits here
    // (push-whole-file callers may not have read yet); pure garbage fails
    // cleanly instead of buffering without bound.
    if (impl_->buf_.size() > budget && !impl_->ensureInit()) {
      impl_->markFailed();
      return false;
    }
  }
  impl_->compact();
  return true;
}

void StreamingMp3::finish() {
  impl_->finished_ = true;
  if (!impl_->inited_ && !impl_->buf_.empty() && !impl_->ensureInit()) {
    impl_->markFailed();  // undecodable bytes were fed but never synced a frame
  }
  // A read() before finish() may have stopped on underrun, which makes
  // dr_mp3 latch atEnd (see read()); clear it so the buffered remainder can
  // still drain. Once drained for real, atEnd latches again and later
  // pushes no longer resurrect the stream.
  if (impl_->inited_) impl_->mp3_.atEnd = DRMP3_FALSE;
}

size_t StreamingMp3::read(int16_t* out, size_t frames) {
  if (!out || frames == 0) return 0;
  if (!impl_->ensureInit()) return 0;
  // dr_mp3's callback decoder treats a short onRead as end-of-stream and
  // latches atEnd, refusing to decode further frames even after more bytes
  // are pushed. Its partial-frame state (dataSize/dataConsumed) survives,
  // so clearing the latch before each read while the stream is still open
  // resumes exactly where the underrun stopped.
  if (!impl_->finished_) impl_->mp3_.atEnd = DRMP3_FALSE;
  const size_t n = size_t(drmp3_read_pcm_frames_s16(&impl_->mp3_, frames, out));
  impl_->compact();
  return n;
}

uint32_t StreamingMp3::rate() const {
  return impl_->ensureInit() ? impl_->mp3_.sampleRate : 0;
}

uint32_t StreamingMp3::channels() const {
  return impl_->ensureInit() ? impl_->mp3_.channels : 0;
}

bool StreamingMp3::ready() const {
  return impl_->ensureInit();
}

bool StreamingMp3::failed() const {
  return impl_ && impl_->failed_;
}

}  // namespace sr::audio
