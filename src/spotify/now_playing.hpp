#pragma once
#include <cstdint>
#include <string>

namespace sr {

// The song on the air, from any source (Soloist, a local file, a test source). Empty title =
// nothing playing (the wheel shows just the input's name).
struct NowPlaying {
  std::string title;
  std::string artist;
  std::string album;
  std::string imageUrl;  // Spotify: https://i.scdn.co/image/<hex>
  std::string trackId;   // Spotify: the track URI; local files: the path
  uint32_t durationMs = 0;
};

}  // namespace sr
