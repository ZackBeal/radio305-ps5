#pragma once
// Local music files (MP3, FLAC, OGG Vorbis, WAV) for the folders in VI-Patch's
// radio/ directory, with the same decoders VI-Patch's own player uses.
#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>

namespace sr {

class AudioDecoder {
 public:
  virtual ~AudioDecoder() = default;
  virtual uint32_t rate() const = 0;
  virtual uint32_t channels() const = 0;
  // Interleaved s16, channels() per frame. Returns frames; 0 = end of file.
  virtual size_t read(int16_t* out, size_t frames) = 0;
  virtual bool seek(uint64_t frame) = 0;
  // From the file's tags (empty when it has none).
  std::string title, artist;

  // nullptr + err when the file can't be opened/decoded. tags=false skips tag reading.
  static std::unique_ptr<AudioDecoder> open(const std::string& path, bool tags, std::string& err);
};

// .mp3 .flac .ogg .wav (any case), like VI-Patch's player.
bool isAudioFile(const std::string& name);

// ID3v2 title/artist from the start of an MP3 file. Exposed for tests.
void readId3(const uint8_t* p, size_t n, std::string& title, std::string& artist);
// "Artist - Title.mp3" -> artist, title; otherwise the name without extension.
void titleFromFileName(const std::string& path, std::string& title, std::string& artist);

}  // namespace sr
