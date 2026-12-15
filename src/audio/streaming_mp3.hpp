// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 ZackBeal
#pragma once
// Push-mode MP3 decoder for network/DLNA sources: compressed bytes arrive in
// arbitrary chunks via push(); decoded PCM frames are pulled with read().
#include <cstddef>
#include <cstdint>
#include <memory>

namespace sr::audio {

class StreamingMp3 {
 public:
  StreamingMp3();
  ~StreamingMp3();

  // Push received MP3 bytes. Can be called many times with arbitrary chunk sizes.
  // Returns true if accepted; false on allocation failure.
  bool push(const void* data, size_t size);

  // Mark end of stream (no more push() calls coming). Causes read() to return
  // 0 instead of underrun once the buffered data is exhausted.
  void finish();

  // Attempt to decode up to `frames` PCM frames into `out` (interleaved s16,
  // channels() per frame). Returns the number of frames produced.
  // Returns 0 when (a) no header seen yet, or (b) buffered data exhausted
  // and more is expected (caller should push() more), or (c) finish() has
  // been called and all remaining frames have been emitted.
  size_t read(int16_t* out, size_t frames);

  // After the first frame decodes, these reflect the stream's actual format.
  // Before that they return 0.
  uint32_t rate() const;
  uint32_t channels() const;

  // True once a complete MP3 frame header has been successfully parsed.
  bool ready() const;

  // True after an unrecoverable failure: an oversized ID3v2 tag, the
  // pre-init search budget exhausted without syncing a frame, allocation
  // failure, or finish() with undecodable buffered bytes.
  bool failed() const;

 private:
  // Use PIMPL to keep dr_mp3.h out of the header.
  struct Impl;
  std::unique_ptr<Impl> impl_;
};

}  // namespace sr::audio
