// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 ZackBeal
#pragma once
// Plays the music folders (radio_dir) into the pipeline (48 kHz
// s16 stereo, like the Spotify path). One folder is active at a time; every folder
// keeps its place (song and position) while another one plays. Shuffle and tags follow radio.txt.
#include <atomic>
#include <functional>
#include <mutex>
#include <vector>

#include "../audio/pcm_pipeline.hpp"
#include "../spotify/now_playing.hpp"
#include "controllable.hpp"
#include "music_library.hpp"

namespace sr {

class FilePlayer final : public Controllable {
 public:
  static constexpr uint32_t kRate = 48000;
  using TrackFn = std::function<void(const NowPlaying&)>;

  FilePlayer(const MusicLibrary& lib, TrackFn onTrack);
  // Per-folder track callback: the folder index comes with each song, so the switch can drop a
  // song announced by a folder that is no longer current. Used instead of the TrackFn while set.
  // Set before run().
  void setOnTrackFolder(std::function<void(int, const NowPlaying&)> cb);
  // Blocks until `running` goes false.
  void run(PcmPipeline& pipe, const std::atomic<bool>& running);

  // Folder to play (an index into lib.folders()); -1 = none (Spotify is on).
  void activate(int folder);
  void next() override { skip_ = 1; }
  void previous() override { skip_ = -1; }
  void setPaused(bool p) override { paused_ = p; }
  // Announce the current song again (after the wheel label was used by Spotify).
  void reannounce() { reannounce_ = true; }

 private:
  struct Place {
    std::vector<size_t> order;
    size_t pos = 0;
    uint64_t frame = 0;  // where to resume inside the song (at the file's rate)
  };

  const MusicLibrary& lib_;
  TrackFn onTrack_;
  std::function<void(int, const NowPlaying&)> onTrackFolder_;
  std::vector<Place> places_;
  std::atomic<int> want_{-1};
  std::atomic<int> skip_{0};
  std::atomic<bool> paused_{false}, reannounce_{false};
};

}  // namespace sr
