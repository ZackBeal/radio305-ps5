#pragma once
// Owns the cspot session. Auth order:
//   1. stored reusable credentials (<kDataDir>/credentials.json)
//   2. Zeroconf: advertise a Spotify Connect device and wait for the phone app
// Once authenticated, the phone's Spotify app is the remote control.
#include <atomic>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

#include "../audio/pcm_pipeline.hpp"
#include "../sink/sinks.hpp"
#include "../source/controllable.hpp"

namespace cspot {
class SpircHandler;
}

namespace sr {

struct SessionConfig {
  std::string deviceName = "PS5 Radio";
  uint16_t zeroconfPort = 7864;
  int bitrate = 320;  // 96/160/320 (Ogg Vorbis); 320 needs Premium
  bool debug = false;  // also log cspot/bell debug lines
};

class SpotifySession final : public Controllable {
 public:
  SpotifySession(SessionConfig cfg, PcmPipeline& pipe,
                 std::vector<MetadataSink*> metaSinks);
  ~SpotifySession();

  // Blocks: authenticate, then pump packets until stop(). Returns false on
  // auth failure so the caller can back off and retry.
  bool run();
  void stop() { running_ = false; }

  // Control hooks for the game side (D-pad combos etc.)
  void next() override;
  void previous() override;
  void setPaused(bool paused) override;

 private:
  SessionConfig cfg_;
  PcmPipeline& pipe_;
  std::vector<MetadataSink*> meta_;
  std::shared_ptr<cspot::SpircHandler> handler() const;
  mutable std::mutex hmx_;
  std::shared_ptr<cspot::SpircHandler> handler_;  // guarded by hmx_
  std::atomic<bool> trackLoaded_{false};
  std::atomic<bool> running_{true};
};

}  // namespace sr
