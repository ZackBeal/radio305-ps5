#include "station_switch.hpp"

#include <cstdio>

#include "../art/cover_art.hpp"
#include "../platform/platform.hpp"

namespace sr {

StationSwitch::StationSwitch(const MusicLibrary& lib, FilePlayer& files, PcmPipeline& pipe,
                             std::vector<MetadataSink*> outs, Display display, Gains gains,
                             std::string spotifyCoverPath)
    : lib_(lib), files_(files), pipe_(pipe), outs_(std::move(outs)), display_(std::move(display)), gains_(gains),
      spotifyCoverPath_(std::move(spotifyCoverPath)) {}

void StationSwitch::setSpotify(Controllable* c, std::atomic<bool>* netMuted) {
  std::lock_guard<std::mutex> lk(mx_);
  spotify_ = c;
  netMuted_ = netMuted;
  if (netMuted_) *netMuted_ = !lib_.folders()[size_t(cur_)].spotify;
}

// ---- Spotify side: cached always, shown only while folder 0 is tuned ----
void StationSwitch::SpotifyMeta::onNowPlaying(const NowPlaying& np) {
  std::lock_guard<std::mutex> lk(s_.mx_);
  s_.spotifyNp_ = np;
  s_.haveSpotifyNp_ = true;
  if (s_.lib_.folders()[size_t(s_.cur_)].spotify)
    for (auto* m : s_.outs_) m->onNowPlaying(np);
}
void StationSwitch::SpotifyMeta::onPlaybackState(bool playing) {
  std::lock_guard<std::mutex> lk(s_.mx_);
  s_.spotifyPlaying_ = playing;
  if (s_.lib_.folders()[size_t(s_.cur_)].spotify)
    for (auto* m : s_.outs_) m->onPlaybackState(playing);
}
void StationSwitch::SpotifyMeta::onCoverArt(const std::vector<uint8_t>& rgba) {
  std::lock_guard<std::mutex> lk(s_.mx_);
  s_.spotifyCover_ = rgba;
  if (s_.lib_.folders()[size_t(s_.cur_)].spotify)
    for (auto* m : s_.outs_) m->onCoverArt(rgba);
  // Remembered for the Spotify folder's picture at the next game start.
  if (!s_.spotifyCoverPath_.empty() && rgba.size() == kIconBytes)
    if (FILE* f = std::fopen(s_.spotifyCoverPath_.c_str(), "wb")) {
      std::fwrite(rgba.data(), 1, rgba.size(), f);
      std::fclose(f);
    }
}

void StationSwitch::onFileTrack(const NowPlaying& np) {
  std::lock_guard<std::mutex> lk(mx_);
  if (lib_.folders()[size_t(cur_)].spotify) return;
  for (auto* m : outs_) m->onNowPlaying(np);
}

// ---- switching ----
void StationSwitch::enter(int k, bool announce) {
  const MusicFolder& f = lib_.folders()[size_t(k)];
  cur_ = k;
  if (display_.setName) display_.setName(f.shown);
  if (display_.setBoostDb) display_.setBoostDb(f.spotify ? gains_.spotifyDb : gains_.musicDb);
  if (f.spotify) {
    files_.activate(-1);
    if (netMuted_) *netMuted_ = false;
    if (announce) {
      if (haveSpotifyNp_)
        for (auto* m : outs_) m->onNowPlaying(spotifyNp_);
      else
        for (auto* m : outs_) m->onNowPlaying({f.shown, "", "", "", "", 0});
      // The folder's own picture was just put up by VI-Patch; the album art replaces it.
      if (!spotifyCover_.empty())
        for (auto* m : outs_) m->onCoverArt(spotifyCover_);
    }
    if (resumeSpotify_ && !userPaused_ && spotify_) spotify_->setPaused(false);
    resumeSpotify_ = false;
  } else {
    if (netMuted_) *netMuted_ = true;
    if (display_.folderPicture) display_.folderPicture();  // VI-Patch shows the folder's picture
    files_.setPaused(userPaused_);
    files_.activate(k);
    if (announce) files_.reannounce();
  }
}

void StationSwitch::start(int k) {
  std::lock_guard<std::mutex> lk(mx_);
  if (k < 0 || size_t(k) >= lib_.folders().size()) k = 0;
  enter(k, true);
}

void StationSwitch::selectFolder(int k) {
  std::lock_guard<std::mutex> lk(mx_);
  if (k < 0 || size_t(k) >= lib_.folders().size() || k == cur_) return;
  const bool wasSpotify = lib_.folders()[size_t(cur_)].spotify;
  logf("radio: folder %d \"%s\" -> %d \"%s\"", cur_, lib_.folders()[size_t(cur_)].shown.c_str(), k,
       lib_.folders()[size_t(k)].shown.c_str());
  if (wasSpotify && spotifyPlaying_ && spotify_) {  // pause Spotify while a music folder plays
    spotify_->setPaused(true);
    resumeSpotify_ = true;
  }
  pipe_.requestFlush();  // the old folder's buffered audio must not play under the new name
  enter(k, true);
  if (!rememberPath_.empty())
    if (FILE* f = std::fopen(rememberPath_.c_str(), "wb")) {
      std::fprintf(f, "%s\n", lib_.folders()[size_t(k)].shown.c_str());
      std::fclose(f);
    }
}

void StationSwitch::nextFolder() {
  int k = -1;
  {
    std::lock_guard<std::mutex> lk(mx_);
    const int n = int(lib_.folders().size());
    for (int i = 1; i < n && k < 0; ++i) {
      const int c = (cur_ + i) % n;
      const MusicFolder& f = lib_.folders()[size_t(c)];
      if (f.spotify || !f.tracks.empty()) k = c;
    }
  }
  if (k >= 0) selectFolder(k);
  else logf("radio: L2+R2: no other channel to switch to");
}

void StationSwitch::next() {
  std::lock_guard<std::mutex> lk(mx_);
  if (lib_.folders()[size_t(cur_)].spotify) {
    if (spotify_) spotify_->next();
  } else {
    files_.next();
  }
}
void StationSwitch::previous() {
  std::lock_guard<std::mutex> lk(mx_);
  if (lib_.folders()[size_t(cur_)].spotify) {
    if (spotify_) spotify_->previous();
  } else {
    files_.previous();
  }
}
void StationSwitch::setPaused(bool p) {
  std::lock_guard<std::mutex> lk(mx_);
  userPaused_ = p;
  if (lib_.folders()[size_t(cur_)].spotify) {
    if (spotify_) spotify_->setPaused(p);
  } else {
    files_.setPaused(p);
  }
}

}  // namespace sr
