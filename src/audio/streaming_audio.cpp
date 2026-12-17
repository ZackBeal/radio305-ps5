// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 ZackBeal
#include "streaming_audio.hpp"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <limits>
#include <string>
#include <utility>

namespace sr {
namespace {

// ASCII-lowercased copy of a hint string, for case-insensitive matching.
std::string lowerCopy(std::string_view s) {
  std::string out(s);
  for (char& c : out) {
    if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
  }
  return out;
}

uint32_t clampRate(uint32_t rate) {
  if (rate < 8000) return 8000;
  if (rate > 192000) return 192000;
  return rate;
}

uint32_t clampChannels(uint32_t channels) {
  if (channels < 1) return 1;
  if (channels > 2) return 2;
  return channels;
}

// Parse an unsigned decimal parameter such as "rate=44100" (already
// lowercased) out of `lower`. Returns false when absent or not numeric.
bool parseUintParam(const std::string& lower, const char* key, uint32_t& out) {
  const std::size_t pos = lower.find(key);
  if (pos == std::string::npos) return false;
  std::size_t i = pos + std::strlen(key);
  while (i < lower.size() && (lower[i] == ' ' || lower[i] == '\t')) ++i;
  if (i >= lower.size() || lower[i] < '0' || lower[i] > '9') return false;
  uint64_t value = 0;
  while (i < lower.size() && lower[i] >= '0' && lower[i] <= '9') {
    value = value * 10 + uint64_t(lower[i] - '0');
    if (value > 1000000000ULL) value = 1000000000ULL;  // saturate; clamped later
    ++i;
  }
  out = static_cast<uint32_t>(value);
  return true;
}

struct HintResult {
  StreamFormat format = StreamFormat::Unknown;
  uint32_t rate = 44100;
  uint32_t channels = 2;
};

// Classify one hint (Content-Type or a protocolInfo string such as
// "http-get:*:audio/L16;rate=44100;channels=2:*"). The earliest recognised
// audio token in the string wins; unrecognised or generic hints (including
// application/octet-stream) yield Unknown.
HintResult classifyHint(std::string_view hint) {
  HintResult result;
  if (hint.empty()) return result;
  const std::string lower = lowerCopy(hint);
  struct Token {
    const char* text;
    StreamFormat format;
  };
  static constexpr Token kTokens[] = {
      {"audio/mpeg", StreamFormat::Mp3},
      {"audio/mp3", StreamFormat::Mp3},
      {"audio/wav", StreamFormat::Wav},
      {"audio/x-wav", StreamFormat::Wav},
      {"audio/wave", StreamFormat::Wav},
      {"audio/vnd.wave", StreamFormat::Wav},
      {"audio/l16", StreamFormat::L16},
  };
  std::size_t bestPos = std::string::npos;
  for (const Token& token : kTokens) {
    const std::size_t pos = lower.find(token.text);
    if (pos != std::string::npos && pos < bestPos) {
      bestPos = pos;
      result.format = token.format;
    }
  }
  if (result.format == StreamFormat::L16) {
    uint32_t rate = 0;
    if (parseUintParam(lower, "rate=", rate)) result.rate = clampRate(rate);
    uint32_t channels = 0;
    if (parseUintParam(lower, "channels=", channels)) {
      result.channels = clampChannels(channels);
    }
  }
  return result;
}

uint16_t readLe16(const uint8_t* p) {
  return static_cast<uint16_t>(uint16_t(p[0]) | (uint16_t(p[1]) << 8));
}

uint32_t readLe32(const uint8_t* p) {
  return uint32_t(p[0]) | (uint32_t(p[1]) << 8) | (uint32_t(p[2]) << 16) |
         (uint32_t(p[3]) << 24);
}

bool startsWith(const std::vector<uint8_t>& buf, const char* prefix, std::size_t len) {
  if (buf.size() < len) return false;
  return std::memcmp(buf.data(), prefix, len) == 0;
}

}  // namespace

StreamingAudio::StreamingAudio(std::string_view hintContentType,
                               std::string_view hintProtocolInfo) {
  HintResult hint = classifyHint(hintContentType);
  if (hint.format == StreamFormat::Unknown) hint = classifyHint(hintProtocolInfo);
  if (hint.format == StreamFormat::Unknown) return;  // sniff from the bytes
  format_ = hint.format;
  sniffing_ = false;
  switch (format_) {
    case StreamFormat::Mp3:
      mp3_ = std::make_unique<audio::StreamingMp3>();
      break;
    case StreamFormat::L16:
      rate_ = hint.rate;
      channels_ = hint.channels;
      frameBytes_ = channels_ * 2;
      break;
    case StreamFormat::Wav:
    case StreamFormat::Unknown:
      break;
  }
}

void StreamingAudio::push(const uint8_t* data, size_t n) {
  if (!data || n == 0 || finished_ || failed_) return;
  if (sniffing_) {
    sniffBuf_.insert(sniffBuf_.end(), data, data + n);
    tryDecideSniff(false);
    return;
  }
  feedBytes(data, n);
}

void StreamingAudio::finish() {
  if (finished_) return;
  finished_ = true;
  if (sniffing_) tryDecideSniff(true);  // falls back to MP3 when undecided
  switch (format_) {
    case StreamFormat::Mp3:
      if (mp3_) {
        mp3_->finish();
        if (mp3_->failed()) {
          failed_ = true;
        } else if (mp3Fed_ && !mp3_->ready()) {
          failed_ = true;  // bytes fed but a frame never initialized
        }
      } else if (mp3Fed_) {
        failed_ = true;
      }
      break;
    case StreamFormat::Wav:
      processWav();
      // A header that never completed (no fmt, or no data chunk at all) by
      // end of stream is malformed, not merely drained.
      if (!failed_ && (!wavFmtParsed_ || !wavDataSeen_)) failed_ = true;
      break;
    case StreamFormat::L16:
      carry_.clear();  // drop the partial trailing frame
      break;
    case StreamFormat::Unknown:
      break;
  }
  if (sniffing_ && !sniffBuf_.empty()) failed_ = true;  // never decided, bytes stranded
}

size_t StreamingAudio::read(int16_t* stereoOut, size_t maxFrames) {
  if (!stereoOut || maxFrames == 0 || failed_) return 0;
  if (format_ == StreamFormat::Mp3) {
    if (!mp3_) return 0;
    const uint32_t ch = mp3_->channels();
    if (ch == 2) return mp3_->read(stereoOut, maxFrames);
    if (ch == 1) {
      monoScratch_.resize(maxFrames);
      const size_t frames = mp3_->read(monoScratch_.data(), maxFrames);
      for (size_t i = 0; i < frames; ++i) {
        stereoOut[i * 2] = monoScratch_[i];
        stereoOut[i * 2 + 1] = monoScratch_[i];
      }
      return frames;
    }
    return 0;
  }
  if (format_ != StreamFormat::Wav && format_ != StreamFormat::L16) return 0;
  const size_t availFrames = (outQueue_.size() - outHead_) / 2;
  const size_t frames = std::min(availFrames, maxFrames);
  if (frames == 0) return 0;
  std::memcpy(stereoOut, outQueue_.data() + outHead_, frames * 2 * sizeof(int16_t));
  outHead_ += frames * 2;
  if (outHead_ == outQueue_.size()) {
    outQueue_.clear();
    outHead_ = 0;
  } else if (outHead_ >= 65536) {
    outQueue_.erase(outQueue_.begin(),
                     outQueue_.begin() + static_cast<std::ptrdiff_t>(outHead_));
    outHead_ = 0;
  }
  return frames;
}

bool StreamingAudio::ready() const {
  if (failed_) return false;
  switch (format_) {
    case StreamFormat::Mp3:
      return mp3_ && mp3_->ready() && mp3_->rate() > 0 &&
             (mp3_->channels() == 1 || mp3_->channels() == 2);
    case StreamFormat::Wav:
      return wavFmtParsed_ && rate_ > 0 && (channels_ == 1 || channels_ == 2);
    case StreamFormat::L16:
      return rate_ > 0 && (channels_ == 1 || channels_ == 2);
    case StreamFormat::Unknown:
      return false;
  }
  return false;
}

bool StreamingAudio::failed() const { return failed_; }

uint32_t StreamingAudio::rate() const {
  if (format_ == StreamFormat::Mp3) return mp3_ ? mp3_->rate() : 0;
  return rate_;
}

uint32_t StreamingAudio::channels() const {
  if (format_ == StreamFormat::Mp3) return mp3_ ? mp3_->channels() : 0;
  return channels_;
}

StreamFormat StreamingAudio::format() const { return format_; }

const char* StreamingAudio::formatName() const {
  switch (format_) {
    case StreamFormat::Mp3: return "mp3";
    case StreamFormat::Wav: return "wav";
    case StreamFormat::L16: return "l16";
    case StreamFormat::Unknown: return "unknown";
  }
  return "unknown";
}

bool StreamingAudio::tryDecideSniff(bool atFinish) {
  if (!sniffing_) return true;
  if (startsWith(sniffBuf_, "ID3", 3)) {
    beginMp3();
    return true;
  }
  if (sniffBuf_.size() >= 2 && sniffBuf_[0] == 0xFF &&
      (sniffBuf_[1] & 0xE0) == 0xE0) {
    beginMp3();  // valid MP3 frame sync
    return true;
  }
  if (startsWith(sniffBuf_, "RIFF", 4) && sniffBuf_.size() >= 12 &&
      std::memcmp(sniffBuf_.data() + 8, "WAVE", 4) == 0) {
    beginWav();
    return true;
  }
  if (sniffBuf_.size() >= 16 || atFinish) {
    beginMp3();  // fallback once 16 bytes are buffered (or at end of stream)
    return true;
  }
  return false;
}

void StreamingAudio::beginMp3() {
  format_ = StreamFormat::Mp3;
  sniffing_ = false;
  mp3_ = std::make_unique<audio::StreamingMp3>();
  flushSniff();
}

void StreamingAudio::beginWav() {
  format_ = StreamFormat::Wav;
  sniffing_ = false;
  flushSniff();
}

void StreamingAudio::flushSniff() {
  if (sniffBuf_.empty()) return;
  std::vector<uint8_t> bytes = std::move(sniffBuf_);
  sniffBuf_.clear();
  feedBytes(bytes.data(), bytes.size());
}

void StreamingAudio::feedBytes(const uint8_t* data, size_t n) {
  if (!data || n == 0 || failed_) return;
  switch (format_) {
    case StreamFormat::Mp3:
      if (mp3_) {
        mp3Fed_ = true;
        if (!mp3_->push(data, n) || mp3_->failed()) failed_ = true;
      }
      break;
    case StreamFormat::Wav:
      buf_.insert(buf_.end(), data, data + n);
      processWav();
      break;
    case StreamFormat::L16:
      for (size_t i = 0; i < n; ++i) {
        carry_.push_back(data[i]);
        if (carry_.size() == frameBytes_) decodeL16Frame();
      }
      break;
    case StreamFormat::Unknown:
      break;
  }
}

void StreamingAudio::queueStereo(int16_t left, int16_t right) {
  outQueue_.push_back(left);
  outQueue_.push_back(right);
}

void StreamingAudio::processWav() {
  if (failed_) return;
  const auto consume = [this](size_t n) {
    buf_.erase(buf_.begin(), buf_.begin() + static_cast<std::ptrdiff_t>(n));
  };
  while (true) {
    switch (wavState_) {
      case WavState::Riff: {
        if (buf_.size() < 12) return;
        if (std::memcmp(buf_.data(), "RIFF", 4) != 0 ||
            std::memcmp(buf_.data() + 8, "WAVE", 4) != 0) {
          failed_ = true;
          buf_.clear();
          return;
        }
        consume(12);  // the RIFF size (possibly 0xFFFFFFFF) is not needed
        wavState_ = WavState::ChunkHeader;
        break;
      }
      case WavState::ChunkHeader: {
        if (buf_.size() < 8) return;
        const bool isFmt = std::memcmp(buf_.data(), "fmt ", 4) == 0;
        const bool isData = std::memcmp(buf_.data(), "data", 4) == 0;
        const uint32_t chunkSize = readLe32(buf_.data() + 4);
        consume(8);
        if (isFmt) {
          // Real fmt chunks are 16, 18 or 40 bytes; refuse absurd sizes
          // rather than buffering an unbounded "header".
          if (chunkSize < 16 || chunkSize > 65536) {
            failed_ = true;
            buf_.clear();
            return;
          }
          fmtBuf_.clear();
          remaining_ = chunkSize;
          chunkPad_ = (chunkSize & 1) != 0;
          wavState_ = WavState::Fmt;
        } else if (isData) {
          if (!wavFmtParsed_) {
            failed_ = true;
            buf_.clear();
            return;
          }
          wavDataSeen_ = true;
          remaining_ = (chunkSize == 0xFFFFFFFF)
                           ? std::numeric_limits<uint64_t>::max()
                           : uint64_t(chunkSize);
          wavState_ = (remaining_ == 0) ? WavState::Done : WavState::Data;
        } else {
          // Unknown chunk (LIST, JUNK, id3 , ...): skip it, pad byte included.
          if (chunkSize == 0xFFFFFFFF) {
            failed_ = true;
            buf_.clear();
            return;
          }
          remaining_ = chunkSize;
          chunkPad_ = (chunkSize & 1) != 0;
          wavState_ = (remaining_ == 0) ? WavState::ChunkHeader : WavState::Skip;
        }
        break;
      }
      case WavState::Fmt: {
        if (buf_.empty()) return;
        const size_t take =
            static_cast<size_t>(std::min<uint64_t>(remaining_, buf_.size()));
        fmtBuf_.insert(fmtBuf_.end(), buf_.begin(),
                       buf_.begin() + static_cast<std::ptrdiff_t>(take));
        consume(take);
        remaining_ -= take;
        if (remaining_ == 0) {
          if (!parseWavFmt()) {
            failed_ = true;
            buf_.clear();
            return;
          }
          wavState_ = chunkPad_ ? WavState::Pad : WavState::ChunkHeader;
        }
        break;
      }
      case WavState::Skip: {
        if (buf_.empty()) return;
        const size_t take =
            static_cast<size_t>(std::min<uint64_t>(remaining_, buf_.size()));
        consume(take);
        remaining_ -= take;
        if (remaining_ == 0) {
          wavState_ = chunkPad_ ? WavState::Pad : WavState::ChunkHeader;
        }
        break;
      }
      case WavState::Pad: {
        if (buf_.empty()) return;
        consume(1);
        wavState_ = WavState::ChunkHeader;
        break;
      }
      case WavState::Data: {
        if (buf_.empty()) return;
        if (remaining_ == 0) {
          wavState_ = WavState::Done;
          break;
        }
        const size_t take =
            static_cast<size_t>(std::min<uint64_t>(remaining_, buf_.size()));
        for (size_t i = 0; i < take; ++i) {
          carry_.push_back(buf_[i]);
          if (carry_.size() == frameBytes_) decodeWavFrame();
        }
        consume(take);
        if (remaining_ != std::numeric_limits<uint64_t>::max()) {
          remaining_ -= take;
          if (remaining_ == 0) wavState_ = WavState::Done;
        }
        break;
      }
      case WavState::Done:
        buf_.clear();
        return;
    }
  }
}

bool StreamingAudio::parseWavFmt() {
  if (fmtBuf_.size() < 16) return false;
  const uint16_t tag = readLe16(fmtBuf_.data());
  const uint16_t channels = readLe16(fmtBuf_.data() + 2);
  const uint32_t rate = readLe32(fmtBuf_.data() + 4);
  const uint16_t bits = readLe16(fmtBuf_.data() + 14);

  bool isFloat = false;
  if (tag == 1) {  // PCM
    if (bits != 16 && bits != 24) return false;
  } else if (tag == 3) {  // IEEE float
    if (bits != 32) return false;
    isFloat = true;
  } else if (tag == 0xFFFE) {  // WAVE_FORMAT_EXTENSIBLE
    if (fmtBuf_.size() < 40) return false;
    // Subformat GUID at offset 24: a tag word (1 = PCM, 3 = float) followed
    // by the fixed tail 00 00 00 00 10 00 80 00 00 AA 00 38 9B 71.
    static constexpr uint8_t kGuidTail[14] = {0x00, 0x00, 0x00, 0x00, 0x10, 0x00, 0x80,
                                              0x00, 0x00, 0xAA, 0x00, 0x38, 0x9B, 0x71};
    if (std::memcmp(fmtBuf_.data() + 26, kGuidTail, sizeof(kGuidTail)) != 0) return false;
    const uint16_t subTag = readLe16(fmtBuf_.data() + 24);
    if (subTag == 1) {
      if (bits != 16 && bits != 24) return false;
    } else if (subTag == 3) {
      if (bits != 32) return false;
      isFloat = true;
    } else {
      return false;
    }
  } else {
    return false;
  }
  if (channels != 1 && channels != 2) return false;
  if (rate < 8000 || rate > 192000) return false;

  rate_ = rate;
  channels_ = channels;
  wavBits_ = bits;
  wavFloat_ = isFloat;
  frameBytes_ = (uint32_t(bits) / 8) * channels_;
  wavFmtParsed_ = true;
  return true;
}

int16_t StreamingAudio::wavSample(const uint8_t* p) const {
  if (wavFloat_) {
    float f = 0.0f;
    std::memcpy(&f, p, sizeof(f));
    if (!(f == f)) return 0;  // NaN
    if (f > 1.0f) f = 1.0f;
    if (f < -1.0f) f = -1.0f;
    return static_cast<int16_t>(std::lround(f * 32767.0f));
  }
  if (wavBits_ == 16) {
    int32_t v = readLe16(p);
    if (v >= 32768) v -= 65536;
    return static_cast<int16_t>(v);
  }
  if (wavBits_ == 24) {
    int32_t v = int32_t(p[0]) | (int32_t(p[1]) << 8) | (int32_t(p[2]) << 16);
    if (v & 0x800000) v -= 0x1000000;
    return static_cast<int16_t>(v >> 8);
  }
  // 32-bit PCM
  const uint32_t bits32 = readLe32(p);
  const int64_t v = (bits32 >= 0x80000000ULL)
                        ? int64_t(bits32) - 4294967296LL
                        : int64_t(bits32);
  return static_cast<int16_t>(v >> 16);
}

void StreamingAudio::decodeWavFrame() {
  const uint32_t bytesPerSample = frameBytes_ / channels_;
  const int16_t first = wavSample(carry_.data());
  if (channels_ == 1) {
    queueStereo(first, first);
  } else {
    queueStereo(first, wavSample(carry_.data() + bytesPerSample));
  }
  carry_.clear();
}

void StreamingAudio::decodeL16Frame() {
  const auto sample = [this](uint32_t index) {
    const std::size_t off = index * 2;
    int32_t v = (int32_t(carry_[off]) << 8) | int32_t(carry_[off + 1]);
    if (v >= 32768) v -= 65536;
    return static_cast<int16_t>(v);
  };
  if (channels_ == 1) {
    const int16_t mono = sample(0);
    queueStereo(mono, mono);
  } else {
    queueStereo(sample(0), sample(1));
  }
  carry_.clear();
}

}  // namespace sr
