#pragma once
#include <cstdint>
#include <string>

namespace sr {

// Mirrors cspot::TrackInfo (cspot/include/TrackQueue.h) without leaking cspot
// headers into sinks.
struct NowPlaying {
  std::string title;
  std::string artist;
  std::string album;
  std::string imageUrl;  // https://i.scdn.co/image/<hex> — fetch with curl for album art
  std::string trackId;
  uint32_t durationMs = 0;
};

}  // namespace sr
