#pragma once
// Optional PS5 notification for each new song (config song_notify=1; off by default).
//
// - Only real songs: they carry a track id (Spotify URI or file path). The station's status lines
//   ("Starting...", "Nothing playing", ...) don't, and cancel a pending announcement.
// - Each song once: a re-send of the same song (input switch back, label refresh) is ignored.
// - Only where you land: a song is announced after it has stayed kSettleS, so quick skips or
//   cycling through the inputs don't queue a notification per song.
#include <chrono>
#include <condition_variable>
#include <functional>
#include <mutex>
#include <string>
#include <thread>

#include "sinks.hpp"

namespace sr {

class SongNotifier final : public MetadataSink {
 public:
  static constexpr double kSettleS = 2.0;
  using Clock = std::chrono::steady_clock;

  explicit SongNotifier(std::function<void(const std::string&)> send, double settleS = kSettleS);
  ~SongNotifier() override;
  void onNowPlaying(const NowPlaying& np) override;
  // The notification text: "♫ title — artist" (no dash without an artist).
  static std::string text(const NowPlaying& np);

 private:
  void run();

  std::function<void(const std::string&)> send_;
  Clock::duration settle_;
  std::mutex mu_;
  std::condition_variable cv_;
  NowPlaying pending_;
  bool havePending_ = false, stop_ = false;
  Clock::time_point since_;
  std::string announced_;  // trackId of the last announced song
  std::thread thread_;
};

}  // namespace sr
