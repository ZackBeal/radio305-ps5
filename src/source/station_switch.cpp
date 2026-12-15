// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 ZackBeal
#include "station_switch.hpp"

#include <cstdio>
#include <exception>

#include "../art/cover_art.hpp"
#include "../art/no_artwork.hpp"
#include "../platform/platform.hpp"
#include "embedded_art.hpp"

namespace sr {

StationSwitch::StationSwitch(const MusicLibrary& lib, FilePlayer& files, PcmPipeline& pipe,
                             std::vector<MetadataSink*> outs, Display display, Gains gains,
                             std::string spotifyCoverPath)
    : lib_(lib), files_(files), pipe_(pipe), outs_(std::move(outs)), display_(std::move(display)), gains_(gains),
      spotifyCoverPath_(std::move(spotifyCoverPath)) {
  if (display_.folderPicture) {
    try {
      artThread_ = std::thread(&StationSwitch::runArt, this);
    } catch (const std::exception& e) {
      // Degrade gracefully without the async cover lookup thread: artThread_
      // stays default-constructed (not joinable), so ~StationSwitch() and
      // every joinable() check on the other paths remain safe.
      logf("station_switch: cannot start the art thread (%s): continuing without async cover lookup", e.what());
    }
  }
}

StationSwitch::~StationSwitch() {
  {
    std::lock_guard<std::mutex> l(artMx_);
    artStop_ = true;
  }
  artCv_.notify_all();
  if (artThread_.joinable()) artThread_.join();
}

void StationSwitch::runArt() {
  std::unique_lock<std::mutex> l(artMx_);
  for (;;) {
    artCv_.wait(l, [&] { return artStop_ || artSeq_ != artDone_; });
    if (artStop_) return;
    const std::string path = artPath_, artist = artArtist_, title = artTitle_;
    const CoverLookup lookup = lookup_;
    const int folder = artFolder_;
    const uint64_t seq = artDone_ = artSeq_;
    l.unlock();
    // the song's own picture, else its folder's, else one looked up (opt-in), else none
    std::vector<uint8_t> bytes, rgba;
    std::string err;
    bool have = readEmbeddedPicture(path, bytes) && decodeCover(bytes.data(), bytes.size(), rgba, err);
    if (!bytes.empty() && !have) logf("music: the cover in %s can't be used: %s", path.c_str(), err.c_str());
    const bool folderPic = folder >= 0 && size_t(folder) < lib_.folders().size() && !lib_.folders()[size_t(folder)].cover.empty();
    if (!have && !folderPic && lookup && lookup(artist, title, bytes)) {
      have = decodeCover(bytes.data(), bytes.size(), rgba, err);
      if (!have) logf("music: the cover found for %s can't be used: %s", path.c_str(), err.c_str());
    }
    {
      std::lock_guard<std::mutex> lk(mx_);
      bool latest;
      {
        std::lock_guard<std::mutex> la(artMx_);
        latest = seq == artSeq_;
      }
      if (latest && folder == cur_ && lib_.folders()[size_t(cur_)].kind == FolderKind::Files)
        display_.folderPicture(have ? rgba : lib_.folders()[size_t(cur_)].cover);  // no cover of its own: the folder's
    }
    l.lock();
  }
}

void StationSwitch::setSpotify(Controllable* c, std::atomic<bool>* netMuted) {
  std::lock_guard<std::mutex> lk(mx_);
  spotify_ = c;
  netMuted_ = netMuted;
  if (netMuted_) *netMuted_ = !lib_.folders()[size_t(cur_)].isSpotify();
}

void StationSwitch::setDlna(Controllable* c, std::function<void(bool)> setActive, std::string deviceName) {
  std::lock_guard<std::mutex> lk(mx_);
  dlna_ = c;
  dlnaSetActive_ = std::move(setActive);
  dlnaDeviceName_ = deviceName.empty() ? "Radio 305" : std::move(deviceName);
  // Called under mx_ like the display callbacks: the renderer's setActive only records the
  // flag (an atomic on its side), so it cannot re-enter here.
  if (dlnaSetActive_) dlnaSetActive_(lib_.folders()[size_t(cur_)].isDlna());
}

// ---- Spotify side: cached always, shown only while folder 0 is tuned ----
void StationSwitch::SpotifyMeta::onNowPlaying(const NowPlaying& np) {
  std::lock_guard<std::mutex> lk(s_.mx_);
  s_.spotifyNp_ = np;
  s_.haveSpotifyNp_ = true;
  if (np.title.empty()) s_.spotifyCover_.clear();  // nothing loaded: its cover goes with it
  if (s_.lib_.folders()[size_t(s_.cur_)].isSpotify()) s_.showSpotify(false);
}
void StationSwitch::SpotifyMeta::onPlaybackState(bool playing) {
  std::lock_guard<std::mutex> lk(s_.mx_);
  s_.spotifyPlaying_ = playing;
  if (s_.lib_.folders()[size_t(s_.cur_)].isSpotify()) {
    for (auto* m : s_.outs_) m->onPlaybackState(playing);
    s_.showSpotify(false);
  }
}
void StationSwitch::SpotifyMeta::onLink(SourceLink link) {
  std::lock_guard<std::mutex> lk(s_.mx_);
  s_.link_ = link;
  if (s_.lib_.folders()[size_t(s_.cur_)].isSpotify()) s_.showSpotify(false);
}
void StationSwitch::SpotifyMeta::onCoverArt(const std::vector<uint8_t>& rgba) {
  std::lock_guard<std::mutex> lk(s_.mx_);
  s_.spotifyCover_ = rgba;
  if (s_.lib_.folders()[size_t(s_.cur_)].isSpotify() && s_.link_ == SourceLink::Ready && !s_.spotifyNp_.title.empty()) {
    for (auto* m : s_.outs_) m->onCoverArt(rgba);
    s_.shownPic_ = 2;
  }
  // Remembered for the Spotify folder's picture at the next game start.
  if (!s_.spotifyCoverPath_.empty() && rgba.size() == kIconBytes)
    if (FILE* f = std::fopen(s_.spotifyCoverPath_.c_str(), "wb")) {
      std::fwrite(rgba.data(), 1, rgba.size(), f);
      std::fclose(f);
    }
}

// ---- DLNA side: cached always, shown only while a DLNA folder is tuned ----
void StationSwitch::onDlnaState(const DlnaInfo& info) {
  std::lock_guard<std::mutex> lk(mx_);
  dlnaInfo_ = info;
  if (!info.playing && !info.paused) dlnaCover_.clear();  // idle again: its picture goes with it
  if (lib_.folders()[size_t(cur_)].isDlna()) {
    for (auto* m : outs_) m->onPlaybackState(info.playing && !info.paused);
    showDlna(false);
  }
}

void StationSwitch::onDlnaCover(const std::vector<uint8_t>& rgba) {
  std::lock_guard<std::mutex> lk(mx_);
  dlnaCover_ = rgba;
  if (lib_.folders()[size_t(cur_)].isDlna() && (dlnaInfo_.playing || dlnaInfo_.paused) && !rgba.empty()) {
    for (auto* m : outs_) m->onCoverArt(rgba);
    shownPic_ = 2;
  }
  if (lib_.folders()[size_t(cur_)].isDlna() && rgba.empty()) showDlna(true);  // back to the fallback picture
}

void StationSwitch::showSpotify(bool force) {
  const MusicFolder& f = lib_.folders()[size_t(cur_)];
  std::string name = f.shown;
  NowPlaying np;
  bool song = false;
  switch (link_) {
    case SourceLink::Connecting:
      np.title = "Starting...";
      break;
    case SourceLink::Offline:
      np.title = "Offline", np.artist = "Soloist isn't running";
      break;
    case SourceLink::SignedOut:
      np.title = "Not signed in", np.artist = "Pair it again from the Spotify app";
      break;
    case SourceLink::Ready:
      if (haveSpotifyNp_ && !spotifyNp_.title.empty()) {
        np = spotifyNp_, song = true;
        if (!spotifyPlaying_) name += " (paused)";
      } else {
        np.title = "Nothing playing", np.artist = connectHint_;
      }
      break;
  }
  if (display_.setName && (force || name != shownName_)) display_.setName(name);
  shownName_ = name;
  if (display_.setSkippable) display_.setSkippable(song);
  const std::string text = np.title + "\n" + np.artist;
  if (force || text != shownText_)
    for (auto* m : outs_) m->onNowPlaying(np);
  shownText_ = text;
  if (song) {  // its album art (none yet: what's there stays until it arrives)
    if (!spotifyCover_.empty() && (force || shownPic_ != 2)) {
      for (auto* m : outs_) m->onCoverArt(spotifyCover_);
      shownPic_ = 2;
    }
  } else if (display_.folderPicture && (force || shownPic_ != 1)) {
    display_.folderPicture(idlePicture());
    shownPic_ = 1;
  }
}

void StationSwitch::showDlna(bool force) {
  const MusicFolder& f = lib_.folders()[size_t(cur_)];
  std::string name = f.shown;
  NowPlaying np;
  const bool active = dlnaInfo_.playing || dlnaInfo_.paused;
  if (active) {
    if (dlnaInfo_.paused || userPaused_) name += " (paused)";
    np.title = dlnaInfo_.title.empty() ? "DLNA stream" : dlnaInfo_.title;
    np.artist = dlnaInfo_.artist;
  } else {
    np.title = "Waiting for cast";
    np.artist = "Cast to \"" + dlnaDeviceName_ + "\"";
  }
  if (display_.setName && (force || name != shownName_)) display_.setName(name);
  shownName_ = name;
  if (display_.setSkippable) display_.setSkippable(false);
  const std::string text = np.title + "\n" + np.artist;
  if (force || text != shownText_)
    for (auto* m : outs_) m->onNowPlaying(np);
  shownText_ = text;
  if (active && !dlnaCover_.empty()) {  // its own art (none yet: what's there stays until it arrives)
    if (force || shownPic_ != 2) {
      for (auto* m : outs_) m->onCoverArt(dlnaCover_);
      shownPic_ = 2;
    }
  } else if (display_.folderPicture && (force || shownPic_ != 1)) {
    display_.folderPicture(f.cover.empty() ? idlePicture() : f.cover);
    shownPic_ = 1;
  }
}

void StationSwitch::onFileTrack(const NowPlaying& np) {
  std::lock_guard<std::mutex> lk(mx_);
  if (lib_.folders()[size_t(cur_)].kind != FolderKind::Files) return;
  for (auto* m : outs_) m->onNowPlaying(np);
  if (artThread_.joinable() && !np.trackId.empty()) {  // the song's own cover (trackId = its path)
    {
      std::lock_guard<std::mutex> la(artMx_);
      artPath_ = np.trackId, artArtist_ = np.artist, artTitle_ = np.title, artFolder_ = cur_, ++artSeq_;
    }
    artCv_.notify_one();
  }
}

// ---- switching ----
void StationSwitch::enter(int k, bool announce) {
  const MusicFolder& f = lib_.folders()[size_t(k)];
  cur_ = k;
  if (display_.setBoostDb) display_.setBoostDb(f.isSpotify() ? gains_.spotifyDb : gains_.musicDb);
  if (f.isSpotify()) {
    files_.activate(-1);
    if (dlnaSetActive_) dlnaSetActive_(false);
    if (netMuted_) *netMuted_ = false;
    if (resumeSpotify_ && !userPaused_ && spotify_) {  // we paused it on the way out: resume
      spotify_->setPaused(false);
      spotifyPlaying_ = true;  // (Soloist confirms in a moment: no "(paused)" flash meanwhile)
    }
    resumeSpotify_ = false;
    if (announce) showSpotify(true);  // the song and its art, or what Spotify is waiting for
  } else if (f.isDlna()) {
    files_.activate(-1);
    if (netMuted_) *netMuted_ = true;
    if (dlnaSetActive_) dlnaSetActive_(true);
    if (dlna_) dlna_->setPaused(userPaused_);
    shownPic_ = 0;
    if (announce) showDlna(true);  // what the renderer is playing, or "Waiting for cast"
  } else {
    if (dlnaSetActive_) dlnaSetActive_(false);
    if (display_.setName) display_.setName(f.shown);
    if (display_.setSkippable) display_.setSkippable(true);
    shownPic_ = 0;
    if (netMuted_) *netMuted_ = true;
    // the song's art thread decides the picture (its own, the folder's, online, none): no flash of
    // the fallback first; without one, the folder's picture right away
    if (display_.folderPicture && (!artThread_.joinable() || !announce)) display_.folderPicture(f.cover);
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
  const bool wasSpotify = lib_.folders()[size_t(cur_)].isSpotify();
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
      if (f.isSpotify() || f.isDlna() || !f.tracks.empty()) k = c;
    }
  }
  if (k >= 0) selectFolder(k);
  else logf("radio: L2+R2: no other channel to switch to");
}

void StationSwitch::next() {
  std::lock_guard<std::mutex> lk(mx_);
  if (lib_.folders()[size_t(cur_)].isSpotify()) {
    if (spotify_) spotify_->next();
  } else if (!lib_.folders()[size_t(cur_)].isDlna()) {  // DLNA: transport is the casting app's
    files_.next();
  }
}
void StationSwitch::previous() {
  std::lock_guard<std::mutex> lk(mx_);
  if (lib_.folders()[size_t(cur_)].isSpotify()) {
    if (spotify_) spotify_->previous();
  } else if (!lib_.folders()[size_t(cur_)].isDlna()) {
    files_.previous();
  }
}
void StationSwitch::setPaused(bool p) {
  std::lock_guard<std::mutex> lk(mx_);
  userPaused_ = p;
  if (lib_.folders()[size_t(cur_)].isSpotify()) {
    if (spotify_) spotify_->setPaused(p);
  } else if (lib_.folders()[size_t(cur_)].isDlna()) {
    if (dlna_) dlna_->setPaused(p);
    showDlna(false);
  } else {
    files_.setPaused(p);
  }
}

}  // namespace sr
