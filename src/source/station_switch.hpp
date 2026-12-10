#pragma once
// Routes our station between Spotify (folder 0) and the music folders ("channels").
// A channel is picked by VI-Patch's "folder k" (L3 on its wheel) or by our own L2+R2
// (nextFolder); from then on next/prev/pause go to that folder's source, only its audio
// reaches the game, and the station's name shows it. Spotify is paused while a music
// folder plays and picks up again when you come back to it.
#include <atomic>
#include <functional>
#include <mutex>
#include <string>
#include <vector>

#include "../audio/pcm_pipeline.hpp"
#include "../sink/sinks.hpp"
#include "controllable.hpp"
#include "file_player.hpp"
#include "music_library.hpp"

namespace sr {

class StationSwitch final : public Controllable {
 public:
  struct Gains {
    float spotifyDb = 6.0f, musicDb = 0.0f;
  };
  // Whoever shows the station in the game (VI-Patch's sink, or our NativeSink). Any may be empty.
  struct Display {
    std::function<void(const std::string&)> setName;  // the channel's name
    std::function<void(float)> setBoostDb;            // Spotify's or the music's make-up gain
    std::function<void()> folderPicture;              // a music folder is on: drop the album art
  };
  StationSwitch(const MusicLibrary& lib, FilePlayer& files, PcmPipeline& pipe, std::vector<MetadataSink*> outs,
                Display display, Gains gains, std::string spotifyCoverPath);
  // The file the current channel's name is written to on every switch (MusicLibrary::startFolder
  // reads it back at the next start). Empty = not remembered (VI-Patch keeps its own).
  void setRememberPath(std::string path) { rememberPath_ = std::move(path); }

  // Spotify's controls (SoloistLink or the bridge) and whether its audio is let through.
  void setSpotify(Controllable* c, std::atomic<bool>* netMuted);
  // Give this to the Spotify side instead of the real sinks.
  MetadataSink& spotifyMeta() { return spotifyMeta_; }
  // FilePlayer's track callback.
  void onFileTrack(const NowPlaying& np);

  void start(int k);         // the folder VI-Patch starts on (no Spotify pause/flush)
  void selectFolder(int k);  // "folder k" from VI-Patch
  void nextFolder();         // L2+R2: the next channel that can play (wraps; empty folders skipped)
  int folder() const { return cur_; }
  bool spotifyActive() const { return lib_.folders()[size_t(cur_)].spotify; }

  // Controllable: VI-Patch's next / prev / Radio On-Off
  void next() override;
  void previous() override;
  void setPaused(bool p) override;

 private:
  class SpotifyMeta final : public MetadataSink {
   public:
    explicit SpotifyMeta(StationSwitch& s) : s_(s) {}
    void onNowPlaying(const NowPlaying& np) override;
    void onPlaybackState(bool playing) override;
    void onCoverArt(const std::vector<uint8_t>& rgba) override;

   private:
    StationSwitch& s_;
  };
  void enter(int k, bool announce);

  const MusicLibrary& lib_;
  FilePlayer& files_;
  PcmPipeline& pipe_;
  std::vector<MetadataSink*> outs_;
  Display display_;
  std::string rememberPath_;
  Gains gains_;
  std::string spotifyCoverPath_;
  SpotifyMeta spotifyMeta_{*this};

  std::mutex mx_;
  int cur_ = 0;
  Controllable* spotify_ = nullptr;
  std::atomic<bool>* netMuted_ = nullptr;
  bool userPaused_ = false;      // Radio Off in VI-Patch
  bool spotifyPlaying_ = false;  // Soloist's last playback_state
  bool resumeSpotify_ = false;   // we paused it when leaving folder 0
  bool haveSpotifyNp_ = false;
  NowPlaying spotifyNp_;
  std::vector<uint8_t> spotifyCover_;
};

}  // namespace sr
