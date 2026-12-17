// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 ZackBeal
#pragma once
// Push-mode multi-format streaming decoder for DLNA/network sources: MP3
// (via StreamingMp3), RIFF/WAVE (PCM 16/24-bit and IEEE float 32-bit) and
// raw big-endian L16 PCM. Compressed or raw bytes arrive in arbitrary chunks
// via push(); decoded interleaved stereo int16 frames are pulled with read().
#include <cstddef>
#include <cstdint>
#include <memory>
#include <string_view>
#include <vector>

#include "streaming_mp3.hpp"

namespace sr {

enum class StreamFormat { Unknown, Mp3, Wav, L16 };

// StreamingAudio is not thread-safe. All methods (push, read, etc.) must be
// called from the same thread. Internal buffers (incl. monoScratch_) are reused
// across calls to amortize allocations.
class StreamingAudio {
 public:
  // hintContentType: raw Content-Type header (e.g. "audio/mpeg", "audio/wav",
  // "audio/L16;rate=44100;channels=2"). hintProtocolInfo is an optional DIDL
  // <res protocolInfo="..."> fallback hint, consulted when the Content-Type
  // is empty or generic (e.g. application/octet-stream). With no usable hint
  // the format is sniffed from the first buffered bytes.
  explicit StreamingAudio(std::string_view hintContentType = {},
                          std::string_view hintProtocolInfo = {});

  // Push received bytes. May be called many times with arbitrary chunk sizes
  // (including one byte at a time); partial frames are carried across calls.
  void push(const uint8_t* data, size_t n);

  // Mark end of stream (no more push() calls coming). Any undecided sniff
  // falls back to MP3; a partial trailing L16/WAV frame is dropped.
  void finish();

  // Always outputs interleaved stereo int16 PCM (duplicating mono to L+R).
  // Returns frames written; 0 means no complete frame is available yet (more
  // push() data needed) or the stream is drained after finish().
  size_t read(int16_t* stereoOut, size_t maxFrames);

  bool ready() const;   // format, sample rate (>0), channels (1 or 2) known
  bool failed() const;  // unrecoverable malformed header / unsupported WAV subformat
  uint32_t rate() const;
  uint32_t channels() const;  // source channels (1 or 2); read() always outputs stereo
  StreamFormat format() const;
  const char* formatName() const;

 private:
  enum class WavState { Riff, ChunkHeader, Fmt, Skip, Pad, Data, Done };

  void feedBytes(const uint8_t* data, size_t n);
  bool tryDecideSniff(bool atFinish);
  void beginMp3();
  void beginWav();
  void flushSniff();
  void queueStereo(int16_t left, int16_t right);
  void processWav();
  bool parseWavFmt();
  int16_t wavSample(const uint8_t* p) const;
  void decodeWavFrame();
  void decodeL16Frame();

  StreamFormat format_ = StreamFormat::Unknown;
  bool sniffing_ = true;
  bool finished_ = false;
  bool failed_ = false;
  bool mp3Fed_ = false;  // any bytes fed to mp3_ (distinguishes empty finish)
  uint32_t rate_ = 0;      // WAV and L16; MP3 values come from mp3_ below
  uint32_t channels_ = 0;  // WAV and L16; MP3 values come from mp3_ below

  std::unique_ptr<audio::StreamingMp3> mp3_;
  std::vector<int16_t> monoScratch_;  // reused mono-MP3 decode buffer (read())
  std::vector<uint8_t> sniffBuf_;

  std::vector<int16_t> outQueue_;  // decoded stereo frames (WAV and L16)
  size_t outHead_ = 0;
  std::vector<uint8_t> carry_;  // partial frame bytes across push() calls

  WavState wavState_ = WavState::Riff;
  std::vector<uint8_t> buf_;     // unconsumed WAV bytes (headers, not yet decoded)
  std::vector<uint8_t> fmtBuf_;  // body of the "fmt " chunk being collected
  uint64_t remaining_ = 0;       // bytes left in the current fmt/skip/data chunk
  bool chunkPad_ = false;        // current fmt/skip chunk has an odd-size pad byte
  bool wavFmtParsed_ = false;
  bool wavDataSeen_ = false;
  bool wavFloat_ = false;
  uint32_t wavBits_ = 0;
  uint32_t frameBytes_ = 0;  // bytes per source frame (WAV and L16)
};

}  // namespace sr
