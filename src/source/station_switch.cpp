// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 ZackBeal
#include "station_switch.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdio>
#include <exception>
#include <mutex>
#include <set>
#include <string>
#include <string_view>

#include "../art/cover_art.hpp"
#include "../art/no_artwork.hpp"
#include "../art/online_covers_cancel.hpp"
#include "../platform/platform.hpp"
#include "embedded_art.hpp"

namespace sr {

namespace {
// The make-up gain an input plays with: Spotify, AirPlay, or the music (Files and DLNA).
float gainFor(const MusicFolder& f, const StationSwitch::Gains& g) {
  if (f.isSpotify()) return g.spotifyDb;
  if (f.isAirPlay()) return g.airplayDb;
  return g.musicDb;
}
// Write a small state file, checking fwrite/fclose: on a short write or close
// error, remove the partial file and log one line per path.
void writeFileChecked(const std::string& path, std::string_view data) {
  if (path.empty()) return;
  FILE* f = std::fopen(path.c_str(), "wb");
  if (!f) return;
  const bool shortWrite = !data.empty() && std::fwrite(data.data(), 1, data.size(), f) != data.size();
  const bool closeErr = std::fclose(f) != 0;
  if (shortWrite || closeErr) {
    static std::mutex logMx;
    static std::set<std::string> logged;
    bool first = false;
    {
      std::lock_guard<std::mutex> l(logMx);
      first = logged.insert(path).second;
    }
    std::remove(path.c_str());
    if (first) logf("station_switch: short write to %s", path.c_str());
  }
}
}  // namespace

StationSwitch::StationSwitch(const MusicLibrary& lib, FilePlayer& files, PcmPipeline& pipe,
                             std::vector<MetadataSink*> outs, Display display, Gains gains,
                             std::string spotifyCoverPath)
    : lib_(lib), files_(files), pipe_(pipe), outs_(std::move(outs)), display_(std::move(display)), gains_(gains),
      spotifyCoverPath_(std::move(spotifyCoverPath)) {
  online_covers_cancel::resetStop();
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
  online_covers_cancel::requestStop();  // wake a lookup in its retry pause before joining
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
      if (latest && cur_ >= 0 && folder == cur_ && lib_.folders()[size_t(cur_)].kind == FolderKind::Files)
        display_.folderPicture(have ? rgba : lib_.folders()[size_t(cur_)].cover);  // no cover of its own: the folder's
    }
    l.lock();
  }
}

void StationSwitch::setSpotify(Controllable* c, std::atomic<bool>* netMuted) {
  std::lock_guard<std::mutex> lk(mx_);
  spotify_ = c;
  netMuted_ = netMuted;
  if (netMuted_) *netMuted_ = cur_ < 0 || !lib_.folders()[size_t(cur_)].isSpotify();  // silent idle stays muted
}

void StationSwitch::setDlna(Controllable* c, std::function<void(bool)> setActive, std::string deviceName) {
  std::lock_guard<std::mutex> lk(mx_);
  dlna_ = c;
  dlnaSetActive_ = std::move(setActive);
  dlnaDeviceName_ = deviceName.empty() ? "Radio 305" : std::move(deviceName);
  // Called under mx_ like the display callbacks: the renderer's setActive only records the
  // flag (an atomic on its side), so it cannot re-enter here.
  if (dlnaSetActive_) dlnaSetActive_(cur_ >= 0 && lib_.folders()[size_t(cur_)].isDlna());
}

// ---- Spotify side: cached always, shown only while folder 0 is tuned ----
void StationSwitch::SpotifyMeta::onNowPlaying(const NowPlaying& np) {
  std::lock_guard<std::mutex> lk(s_.mx_);
  s_.spotifyNp_ = np;
  s_.haveSpotifyNp_ = true;
  if (np.title.empty()) {
    s_.spotifyCover_.clear();  // nothing loaded: its cover goes with it
    s_.spotifyPending_.active = false;
  }
  if (s_.cur_ >= 0 && s_.lib_.folders()[size_t(s_.cur_)].isSpotify()) s_.showSpotify(false);
}
void StationSwitch::SpotifyMeta::onPlaybackState(bool playing) {
  std::lock_guard<std::mutex> lk(s_.mx_);
  const int64_t now = s_.nowLocked();
  // Soloist's echo settles a pending Triangle intent (or it has run out).
  PendingSpotifyPause& pend = s_.spotifyPending_;
  if (pend.active && (pend.wantPaused == !playing || now - pend.atMs >= kSpotifyPendingMs)) pend.active = false;
  const bool wasPlaying = s_.spotifyPlaying_;
  s_.spotifyPlaying_ = playing;
  if (s_.cur_ >= 0 && s_.lib_.folders()[size_t(s_.cur_)].isSpotify()) {
    for (auto* m : s_.outs_) m->onPlaybackState(playing);
    s_.showSpotify(false);
    // A confirmed pause flushes what is left of Spotify's audio. Not a late "paused" echo of a
    // pause-then-play double tap (a play is still asked for). The flush is requested under mx_, as
    // the folder switches do, so a concurrent switch cannot slip in between.
    const bool playIntent = s_.spotifyPending_.active && !s_.spotifyPending_.wantPaused;
    if (!playing && wasPlaying && !playIntent) s_.pipe_.requestFlush();
  }
}
void StationSwitch::SpotifyMeta::onLink(SourceLink link) {
  std::lock_guard<std::mutex> lk(s_.mx_);
  s_.link_ = link;
  if (link != SourceLink::Ready) s_.spotifyPending_.active = false;
  if (s_.cur_ >= 0 && s_.lib_.folders()[size_t(s_.cur_)].isSpotify()) s_.showSpotify(false);
}
void StationSwitch::SpotifyMeta::onCoverArt(const std::vector<uint8_t>& rgba) {
  bool notify = false;
  std::vector<uint8_t> cover;
  {
    std::lock_guard<std::mutex> lk(s_.mx_);
    s_.spotifyCover_ = rgba;
    cover = rgba;  // local copy: callbacks and file I/O run outside mx_
    if (s_.cur_ >= 0 && s_.lib_.folders()[size_t(s_.cur_)].isSpotify() && s_.link_ == SourceLink::Ready && !s_.spotifyNp_.title.empty()) {
      notify = true;
      s_.shownPic_ = 2;
    }
  }
  // Callbacks and the 64 KB cache write run outside mx_ (never hold the lock over I/O).
  if (notify)
    for (auto* m : s_.outs_) m->onCoverArt(cover);
  // Remembered for the Spotify folder's picture at the next game start.
  if (!s_.spotifyCoverPath_.empty() && cover.size() == kIconBytes)
    writeFileChecked(s_.spotifyCoverPath_, std::string_view(reinterpret_cast<const char*>(cover.data()), cover.size()));
}

// ---- DLNA side: cached always, shown only while a DLNA folder is tuned ----
void StationSwitch::onDlnaState(const DlnaInfo& info) {
  std::lock_guard<std::mutex> lk(mx_);
  dlnaInfo_ = info;
  if (!info.playing && !info.paused) {  // idle again: its picture goes with it, and a finished cast
    dlnaCover_.clear();                 // is not left paused for the next one
    dlnaLocalPaused_ = false;
    if (!userPaused_ && dlna_) dlna_->setPaused(false);
  }
  if (cur_ >= 0 && lib_.folders()[size_t(cur_)].isDlna()) {
    for (auto* m : outs_) m->onPlaybackState(info.playing && !info.paused);
    showDlna(false);
  }
}

void StationSwitch::onDlnaCover(const std::vector<uint8_t>& rgba) {
  std::lock_guard<std::mutex> lk(mx_);
  dlnaCover_ = rgba;
  if (cur_ >= 0 && lib_.folders()[size_t(cur_)].isDlna() && (dlnaInfo_.playing || dlnaInfo_.paused) && !rgba.empty()) {
    for (auto* m : outs_) m->onCoverArt(rgba);
    shownPic_ = 2;
  }
  if (cur_ >= 0 && lib_.folders()[size_t(cur_)].isDlna() && rgba.empty()) showDlna(true);  // back to the fallback picture
}

void StationSwitch::setAirPlay(Controllable* control, std::function<void(bool)> setActive, std::string displayName) {
  std::lock_guard<std::mutex> ctl(ctlMx_);  // waits out an in-flight call on the old receiver
  std::lock_guard<std::mutex> lk(mx_);
  const bool changed = control != airPlay_;
  airPlay_ = control;
  airPlaySetActive_ = std::move(setActive);
  airPlayDeviceName_ = displayName.empty() ? "AirPlay" : std::move(displayName);
  if (changed) {  // another receiver, or none: it inherits no resume, hold, state or cover of the last one
    resumeAirPlay_ = false;
    airPlayQueue_.clear();
    airPlayLocalPaused_ = false;
    airPlayInfo_ = AirPlayInfo{};
    airPlayCover_.clear();
    if (cur_ >= 0 && size_t(cur_) < lib_.folders().size() && lib_.folders()[size_t(cur_)].isAirPlay()) showAirPlay(true);
  }
  // Called under mx_ like the display callbacks: the receiver's setActive only records the
  // flag (an atomic on its side), so it cannot re-enter here.
  if (airPlaySetActive_)
    airPlaySetActive_(cur_ >= 0 && size_t(cur_) < lib_.folders().size() && lib_.folders()[size_t(cur_)].isAirPlay());
}

// ---- AirPlay side: cached always, shown only while an AirPlay folder is tuned ----
// Called from the receiver's callbacks, possibly re-entrantly from a call we made into it:
// it takes mx_ only, and never ctlMx_.
void StationSwitch::onAirPlayState(const AirPlayInfo& info) {
  std::lock_guard<std::mutex> lk(mx_);
  airPlayInfo_ = info;
  // A sender that left has nothing to resume. The listener's hold (airPlayLocalPaused_) outlives
  // it, like the receiver's own pause: it comes back with the next session, and Triangle or unbinding
  // releases it.
  if (!info.connected) resumeAirPlay_ = false;
  if (!info.playing && !info.paused) airPlayCover_.clear();  // idle again: its picture goes with it
  if (cur_ >= 0 && lib_.folders()[size_t(cur_)].isAirPlay()) {
    for (auto* m : outs_) m->onPlaybackState(info.connected && info.playing && !info.paused);
    showAirPlay(false);
  }
}

void StationSwitch::onAirPlayCover(const StationSwitch::CoverImage& rgba) {
  std::lock_guard<std::mutex> lk(mx_);
  airPlayCover_ = rgba;
  if (cur_ >= 0 && lib_.folders()[size_t(cur_)].isAirPlay() && airPlayInfo_.connected &&
      (airPlayInfo_.playing || airPlayInfo_.paused) && !rgba.empty()) {
    for (auto* m : outs_) m->onCoverArt(rgba);
    shownPic_ = 2;
  }
  if (cur_ >= 0 && lib_.folders()[size_t(cur_)].isAirPlay() && rgba.empty()) showAirPlay(true);  // back to the fallback picture
}

void StationSwitch::showSpotify(bool force) {
  if (cur_ < 0 || size_t(cur_) >= lib_.folders().size()) return;  // silent idle: nothing to show
  const MusicFolder& f = lib_.folders()[size_t(cur_)];
  std::string name = f.shown;
  NowPlaying np;
  bool song = false;
  bool playing = false;  // what the wheel shows: Soloist's state, or a pending Triangle intent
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
    case SourceLink::Stalled:
      // Issue #1: Soloist kept answering but its audio stopped; sr-launch restarts it.
      np.title = "Spotify stalled", np.artist = "Restarting Soloist";
      break;
    case SourceLink::Ready:
      if (haveSpotifyNp_ && !spotifyNp_.title.empty()) {
        np = spotifyNp_, song = true;
        playing = spotifyEffectivePlayingLocked(nowLocked());
        if (!playing) name += " (paused)";
      } else {
        np.title = "Nothing playing", np.artist = connectHint_;
      }
      break;
  }
  if (display_.setName && (force || name != shownName_)) display_.setName(name);
  shownName_ = name;
  display_.setControls(song, !song ? PauseAction::None : playing ? PauseAction::Pause : PauseAction::Play);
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
  if (cur_ < 0 || size_t(cur_) >= lib_.folders().size()) return;  // silent idle: nothing to show
  const MusicFolder& f = lib_.folders()[size_t(cur_)];
  std::string name = f.shown;
  NowPlaying np;
  const bool active = dlnaInfo_.playing || dlnaInfo_.paused;
  const bool effLocal = userPaused_ || dlnaLocalPaused_;  // held by the listener (wheel or Triangle)
  if (active) {
    if (dlnaInfo_.paused || effLocal) name += " (paused)";
    np.title = dlnaInfo_.title.empty() ? "DLNA stream" : dlnaInfo_.title;
    np.artist = dlnaInfo_.artist;
  } else {
    np.title = "Waiting for cast";
    np.artist = "Cast to \"" + dlnaDeviceName_ + "\"";
  }
  if (display_.setName && (force || name != shownName_)) display_.setName(name);
  shownName_ = name;
  // Pause hint: Play while the listener holds it, Pause while the cast plays; none while the
  // caster paused it (its transport is the caster's to resume).
  const PauseAction pa = (dlnaInfo_.playing || dlnaLocalPaused_) ? (effLocal ? PauseAction::Play : PauseAction::Pause)
                                                                 : PauseAction::None;
  display_.setControls(false, pa);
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

void StationSwitch::showAirPlay(bool force) {
  if (cur_ < 0 || size_t(cur_) >= lib_.folders().size()) return;  // silent idle: nothing to show
  const MusicFolder& f = lib_.folders()[size_t(cur_)];
  std::string name = f.shown;
  NowPlaying np;
  // Active only while the sender is connected: a disconnected receiver always reads "Waiting for AirPlay".
  const bool active = airPlayInfo_.connected && (airPlayInfo_.playing || airPlayInfo_.paused);
  if (active) {
    np.title = airPlayInfo_.title.empty() ? "Streaming" : airPlayInfo_.title;
    np.artist = airPlayInfo_.artist;
    np.album = airPlayInfo_.album;
  } else if (!airPlayInfo_.connected) {
    np.title = "Waiting for AirPlay";
    np.artist = "On iPhone/Mac, pick \"" + airPlayDeviceName_ + "\"";
  } else {
    np.title = "Connected";
    np.artist = "Play audio on your device";
  }
  // Held by the wheel, by Triangle, or by the sender's own pause: shown while connected (the hint says Play).
  if (airPlayInfo_.connected && (userPaused_ || airPlayLocalPaused_ || airPlayInfo_.paused)) name += " (paused)";
  if (display_.setName && (force || name != shownName_)) display_.setName(name);
  shownName_ = name;
  // Skip while the sender plays and takes remote commands (DACP). Triangle: Play while a hold stands (the
  // listener's, or the sender's own pause; releasing needs no DACP), else Pause/Play from the
  // sender's state when DACP is up, else none. None while disconnected or unbound.
  const bool holdShown = airPlayLocalPaused_ || airPlayInfo_.paused;
  const PauseAction pa = !airPlay_ || !airPlayInfo_.connected ? PauseAction::None
                         : holdShown                          ? PauseAction::Play
                         : !airPlayInfo_.canSkip              ? PauseAction::None
                         : airPlayInfo_.playing               ? PauseAction::Pause
                                                              : PauseAction::Play;
  display_.setControls(airPlayInfo_.connected && airPlayInfo_.playing && airPlayInfo_.canSkip, pa);
  const std::string text = np.title + "\n" + np.artist;
  if (force || text != shownText_)
    for (auto* m : outs_) m->onNowPlaying(np);
  shownText_ = text;
  if (active && !airPlayCover_.empty()) {  // its own art (none yet: what's there stays until it arrives)
    if (force || shownPic_ != 2) {
      for (auto* m : outs_) m->onCoverArt(airPlayCover_);
      shownPic_ = 2;
    }
  } else if (display_.folderPicture && (force || shownPic_ != 1)) {
    display_.folderPicture(f.cover.empty() ? idlePicture() : f.cover);
    shownPic_ = 1;
  }
}

// ---- Local (Files) side: the name, the Triangle hint, and the cached song of the folder tuned ----
void StationSwitch::showLocal(bool repaintCover) {
  if (cur_ < 0 || size_t(cur_) >= lib_.folders().size()) return;  // silent idle: nothing to show
  const MusicFolder& f = lib_.folders()[size_t(cur_)];
  const bool paused = userPaused_ || localPaused_;
  const std::string name = f.shown + (paused ? " (paused)" : "");
  if (name != shownName_) {  // an unchanged name is not sent again (a song change never resends it)
    shownName_ = name;
    if (display_.setName) display_.setName(name);
  }
  // The cached song goes out again on entry (repaintCover); onFileTrack forwards a new one itself.
  if (repaintCover && haveLocalNp_ && localNpFolder_ == cur_)
    for (auto* m : outs_) m->onNowPlaying(localNp_);
  // Skip on any folder with songs, even before its first song is announced. Triangle only with a song on
  // the wheel, or while held: Pause while it plays, Play while it is held.
  const bool holdable = haveLocalNp_ || paused;
  display_.setControls(!f.tracks.empty(),
                       !holdable ? PauseAction::None : paused ? PauseAction::Play : PauseAction::Pause);
}

void StationSwitch::onFileTrack(const NowPlaying& np, int folder) {
  std::lock_guard<std::mutex> lk(mx_);
  if (cur_ < 0 || size_t(cur_) >= lib_.folders().size() || lib_.folders()[size_t(cur_)].kind != FolderKind::Files) return;
  if (folder >= 0 && folder != cur_) return;  // announced by a folder we have left: not this input's song
  localNp_ = np;
  haveLocalNp_ = !np.title.empty();
  localNpFolder_ = cur_;
  showLocal(false);
  for (auto* m : outs_) m->onNowPlaying(np);
  if (artThread_.joinable() && !np.trackId.empty()) {  // the song's own cover (trackId = its path)
    {
      std::lock_guard<std::mutex> la(artMx_);
      artPath_ = np.trackId, artArtist_ = np.artist, artTitle_ = np.title, artFolder_ = cur_, ++artSeq_;
    }
    artCv_.notify_one();
  }
}

// ---- Triangle play/pause: the tuned input's own pause; the wheel's pause (setPaused) is untouched ----
int64_t StationSwitch::nowLocked() const {
  if (clockMs_) return clockMs_();
  return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch())
      .count();
}

void StationSwitch::setClockForTest(std::function<int64_t()> clockMs) {
  std::lock_guard<std::mutex> lk(mx_);
  clockMs_ = std::move(clockMs);
}

void StationSwitch::reconcilePending() {
  std::lock_guard<std::mutex> lk(mx_);
  if (!spotifyPending_.active || nowLocked() - spotifyPending_.atMs < kSpotifyPendingMs) return;
  spotifyPending_.active = false;  // unconfirmed and run out: Soloist's own state stands again
  if (cur_ >= 0 && size_t(cur_) < lib_.folders().size() && lib_.folders()[size_t(cur_)].isSpotify()) showSpotify(false);
}

bool StationSwitch::spotifyEffectivePlayingLocked(int64_t now) {
  if (spotifyPending_.active && now - spotifyPending_.atMs < kSpotifyPendingMs) return !spotifyPending_.wantPaused;
  spotifyPending_.active = false;  // no echo in time: Soloist's own state stands again
  return spotifyPlaying_;
}

void StationSwitch::togglePaused() {
  std::lock_guard<std::mutex> ctl(ctlMx_);
  std::vector<bool> pauses;
  bool flush = false;
  {
    std::lock_guard<std::mutex> lk(mx_);
    flush = togglePausedLocked();
    pauses.swap(airPlayQueue_);
  }
  // The sender is called with mx_ released (its callbacks re-enter onAirPlayState), then the
  // flush: a pause must not leave the last buffered audio playing.
  drainAirPlay(pauses);
  if (flush) pipe_.requestFlush();
}

bool StationSwitch::togglePausedLocked() {
  if (cur_ < 0 || size_t(cur_) >= lib_.folders().size()) return false;  // silent idle: nothing to pause
  const MusicFolder& f = lib_.folders()[size_t(cur_)];
  if (f.isSpotify()) {
    if (link_ != SourceLink::Ready || !spotify_ || !haveSpotifyNp_ || spotifyNp_.title.empty()) return false;
    const int64_t now = nowLocked();
    const bool wantPaused = spotifyEffectivePlayingLocked(now);  // playing now: ask for a pause
    spotifyPending_.active = true;
    spotifyPending_.wantPaused = wantPaused;
    spotifyPending_.atMs = now;
    spotify_->setPaused(wantPaused);
    showSpotify(false);
    return false;  // no flush here: the confirmed pause echo flushes (onPlaybackState)
  }
  if (f.isAirPlay()) {
    // Nothing answers while the sender is gone. Releasing a hold needs no DACP; starting a pause (or
    // a play the sender's own pause asks for) does. Triangle writes only airPlayLocalPaused_; the sender
    // follows the wheel's pause as well.
    if (!airPlay_ || !airPlayInfo_.connected) return false;
    const bool holding = airPlayLocalPaused_ || airPlayInfo_.paused;
    if (!holding && !airPlayInfo_.canSkip) return false;
    const bool effPaused = holding || userPaused_ || !airPlayInfo_.playing;
    airPlayLocalPaused_ = !effPaused;
    showAirPlay(false);
    airPlayQueue_.push_back(userPaused_ || airPlayLocalPaused_);
    return airPlayLocalPaused_;  // flushed by togglePaused after the drain
  }
  if (f.isDlna()) {
    if (!dlna_ || (dlnaInfo_.paused && !dlnaLocalPaused_) || (!dlnaInfo_.playing && !dlnaLocalPaused_)) return false;
    const bool effLocal = userPaused_ || dlnaLocalPaused_;
    dlnaLocalPaused_ = !effLocal;
    dlna_->setPaused(userPaused_ || dlnaLocalPaused_);
    showDlna(false);
    return dlnaLocalPaused_;  // flushed by togglePaused after the release
  }
  // Files (Local): its own hold (localPaused_), kept across the wheel's folder changes. The wheel's
  // pause is read, never written. No flush: a resume keeps the buffered audio.
  if (!haveLocalNp_ && !(userPaused_ || localPaused_)) return false;
  const bool effLocal = userPaused_ || localPaused_;
  localPaused_ = !effLocal;
  files_.setPaused(userPaused_ || localPaused_);
  showLocal(false);
  return false;
}

// ---- AirPlay controls: called with mx_ held (the queue) and without it (the calls) ----
void StationSwitch::pauseAirPlayForLeaveLocked(bool inputOff) {
  // The AirPlay input itself is being disabled: the sender keeps playing, and the session is
  // torn down by the receiver's owner. Nothing is armed to resume.
  if (inputOff) {
    resumeAirPlay_ = false;
    return;
  }
  // Only a sender that is playing and takes remote commands is paused: the listener is leaving
  // its audio, and it resumes when they come back (enter). Not if it is already paused.
  if (!airPlay_ || !airPlayInfo_.connected || !airPlayInfo_.playing || airPlayInfo_.paused || !airPlayInfo_.canSkip)
    return;
  airPlayQueue_.push_back(true);
  resumeAirPlay_ = true;
}

void StationSwitch::drainAirPlay(std::vector<bool>& pauses) {
  // Called with ctlMx_ held and mx_ released: the receiver's callbacks re-enter onAirPlayState.
  Controllable* ap = airPlay_;
  for (const bool p : pauses)
    if (ap) ap->setPaused(p);
}

// ---- switching ----
bool StationSwitch::kindEnabledLocked(FolderKind kind) const {
  return size_t(kind) < 4 && enabled_[size_t(kind)];
}

bool StationSwitch::folderEligibleLocked(size_t i) const {
  if (i >= lib_.folders().size()) return false;
  const MusicFolder& f = lib_.folders()[i];
  if (!kindEnabledLocked(f.kind)) return false;
  if (f.kind == FolderKind::Files) return !f.tracks.empty();
  // Spotify shows its status lines even with nothing playing, and a DLNA or AirPlay folder
  // counts while its kind is enabled: entering it activates the renderer or receiver (when
  // one is bound) and "Waiting for cast" / "Waiting for AirPlay" is its idle display, so it
  // needs no tracks of its own.
  return true;
}

int StationSwitch::firstEligibleLocked() const {
  for (size_t i = 0; i < lib_.folders().size(); ++i)
    if (folderEligibleLocked(i)) return int(i);
  return -1;
}

int StationSwitch::nextEligibleLocked() const {
  const int n = int(lib_.folders().size());
  if (n == 0) return -1;
  if (cur_ < 0) return firstEligibleLocked();  // silent idle: the first eligible folder
  for (int i = 1; i < n; ++i) {
    const int c = (cur_ + i) % n;
    if (folderEligibleLocked(size_t(c))) return c;
  }
  return -1;
}

void StationSwitch::enterIdleLocked(bool airPlayOff) {
  // Stop whichever input is being left, then silence everything: this is the clean
  // state when no input is enabled (or none has anything to play).
  if (cur_ >= 0 && size_t(cur_) < lib_.folders().size() && lib_.folders()[size_t(cur_)].isSpotify() &&
      spotifyEffectivePlayingLocked(nowLocked()) && spotify_) {
    spotify_->setPaused(true);
    resumeSpotify_ = true;  // picking Spotify again resumes it, as selectFolder does
  }
  files_.activate(-1);  // stop the file player (also the Files way out)
  if (dlnaSetActive_) dlnaSetActive_(false);
  if (cur_ >= 0 && size_t(cur_) < lib_.folders().size() && lib_.folders()[size_t(cur_)].isAirPlay())
    pauseAirPlayForLeaveLocked(airPlayOff);
  if (airPlaySetActive_) airPlaySetActive_(false);
  if (netMuted_) *netMuted_ = true;
  pipe_.requestFlush();  // the old folder's buffered audio must not play under the idle label
  cur_ = -1;
  allDisabled_ = true;
  if (display_.setBoostDb) display_.setBoostDb(gains_.musicDb);
  if (display_.setName) display_.setName("Radio 305");
  shownName_ = "Radio 305";
  display_.setControls(false, PauseAction::None);
  NowPlaying np;
  np.title = "All inputs off";
  for (auto* m : outs_) m->onNowPlaying(np);
  for (auto* m : outs_) m->onPlaybackState(false);
  shownText_ = np.title + "\n" + np.artist;
  if (display_.folderPicture) display_.folderPicture(idlePicture());
  shownPic_ = 1;
}

void StationSwitch::switchLocked(int k, bool airPlayOff) {
  if (k < 0 || size_t(k) >= lib_.folders().size()) return;
  const bool wasSpotify =
      cur_ >= 0 && size_t(cur_) < lib_.folders().size() && lib_.folders()[size_t(cur_)].isSpotify();
  const bool wasAirPlay =
      cur_ >= 0 && size_t(cur_) < lib_.folders().size() && lib_.folders()[size_t(cur_)].isAirPlay();
  const std::string from =
      cur_ >= 0 && size_t(cur_) < lib_.folders().size() ? lib_.folders()[size_t(cur_)].shown : "";
  logf("radio: folder %d \"%s\" -> %d \"%s\"", cur_, from.c_str(), k, lib_.folders()[size_t(k)].shown.c_str());
  // Pause Spotify while another input plays (a pause the listener just asked for counts as paused)
  if (wasSpotify && spotifyEffectivePlayingLocked(nowLocked()) && spotify_) {
    spotify_->setPaused(true);
    resumeSpotify_ = true;
  }
  if (wasAirPlay) pauseAirPlayForLeaveLocked(airPlayOff);
  pipe_.requestFlush();  // the old folder's buffered audio must not play under the new name
  enter(k, true);
  if (!rememberPath_.empty())
    writeFileChecked(rememberPath_, lib_.folders()[size_t(k)].shown + "\n");
}

void StationSwitch::enter(int k, bool announce) {
  if (k < 0 || size_t(k) >= lib_.folders().size()) {
    enterIdleLocked();
    return;
  }
  const MusicFolder& f = lib_.folders()[size_t(k)];
  cur_ = k;
  allDisabled_ = false;
  // A pending Triangle intent survives leaving and re-entering Spotify until Soloist confirms it or it runs out.
  if (spotifyPending_.active && nowLocked() - spotifyPending_.atMs >= kSpotifyPendingMs) spotifyPending_.active = false;
  if (display_.setBoostDb) display_.setBoostDb(gainFor(f, gains_));
  if (f.isSpotify()) {
    files_.activate(-1);
    if (dlnaSetActive_) dlnaSetActive_(false);
    if (airPlaySetActive_) airPlaySetActive_(false);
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
    if (airPlaySetActive_) airPlaySetActive_(false);
    if (dlnaSetActive_) dlnaSetActive_(true);
    if (dlna_) dlna_->setPaused(userPaused_ || dlnaLocalPaused_);
    shownPic_ = 0;
    if (announce) showDlna(true);  // what the renderer is playing, or "Waiting for cast"
  } else if (f.isAirPlay()) {
    files_.activate(-1);
    if (netMuted_) *netMuted_ = true;
    if (dlnaSetActive_) dlnaSetActive_(false);
    if (airPlaySetActive_) airPlaySetActive_(true);
    // The sender's pause follows the wheel. With the wheel paused it is held paused, even
    // across a sender that reconnected. Otherwise a pause left on the sender is cleared: we
    // paused it on the way out, or a local pause outlived an earlier session. DACP is a no-op
    // while disconnected, so a leftover pause is cleared locally then.
    if (userPaused_ || airPlayLocalPaused_) {
      if (airPlay_) airPlayQueue_.push_back(true);
    } else if (airPlay_ && (airPlayInfo_.paused || (resumeAirPlay_ && airPlayInfo_.connected))) {
      airPlayQueue_.push_back(false);
    }
    resumeAirPlay_ = false;
    shownPic_ = 0;
    if (announce) showAirPlay(true);  // what the receiver is playing, or "Waiting for AirPlay"
  } else {
    if (dlnaSetActive_) dlnaSetActive_(false);
    if (airPlaySetActive_) airPlaySetActive_(false);
    // Re-entering the same Files folder shows its song again; another folder's song is dropped.
    if (localNpFolder_ != cur_) {
      haveLocalNp_ = false;
      localNp_ = NowPlaying{};
    }
    shownPic_ = 0;
    if (netMuted_) *netMuted_ = true;
    // the song's art thread decides the picture (its own, the folder's, online, none): no flash of
    // the fallback first; without one, the folder's picture right away
    if (display_.folderPicture && (!artThread_.joinable() || !announce)) display_.folderPicture(f.cover);
    files_.setPaused(userPaused_ || localPaused_);
    files_.activate(k);
    showLocal(true);  // the name with its pause, the Triangle hint, and the cached song
    if (announce) files_.reannounce();
  }
}

void StationSwitch::start(int k) {
  std::lock_guard<std::mutex> ctl(ctlMx_);
  std::vector<bool> pauses;
  {
    std::lock_guard<std::mutex> lk(mx_);
    startLocked(k);
    pauses.swap(airPlayQueue_);
  }
  drainAirPlay(pauses);
}

void StationSwitch::startLocked(int k) {
  if (k < 0 || size_t(k) >= lib_.folders().size()) k = 0;
  if (folderEligibleLocked(size_t(k))) {
    enter(k, true);  // the requested folder (no Spotify pause/flush, as before)
    return;
  }
  const int first = firstEligibleLocked();  // requested folder off or empty: first that can play
  if (first >= 0)
    enter(first, true);
  else
    enterIdleLocked();  // nothing eligible: clean silent idle
}

void StationSwitch::setGains(float spotifyDb, float musicDb, float airplayDb) {
  std::lock_guard<std::mutex> lk(mx_);
  if (!std::isnan(spotifyDb)) gains_.spotifyDb = std::clamp(spotifyDb, -24.0f, 18.0f);
  if (!std::isnan(musicDb)) gains_.musicDb = std::clamp(musicDb, -24.0f, 18.0f);
  if (!std::isnan(airplayDb)) gains_.airplayDb = std::clamp(airplayDb, -24.0f, 18.0f);
  // Apply the active input's gain at once (the display forwards it to the leveler).
  if (display_.setBoostDb && cur_ >= 0 && size_t(cur_) < lib_.folders().size())
    display_.setBoostDb(gainFor(lib_.folders()[size_t(cur_)], gains_));
}

size_t StationSwitch::activeFolder() const {
  std::lock_guard<std::mutex> lk(mx_);
  return cur_ < 0 ? size_t(-1) : size_t(cur_);  // silent idle: no folder is active
}

bool StationSwitch::selectFolder(size_t index) {
  std::lock_guard<std::mutex> ctl(ctlMx_);
  std::vector<bool> pauses;
  bool ok = false;
  {
    std::lock_guard<std::mutex> lk(mx_);
    ok = selectFolderLocked(index);
    pauses.swap(airPlayQueue_);
  }
  drainAirPlay(pauses);
  return ok;
}

bool StationSwitch::selectFolderLocked(size_t index) {
  if (index >= lib_.folders().size()) return false;
  const int k = int(index);
  if (k == cur_) return true;
  if (!folderEligibleLocked(index)) return false;  // disabled input or an empty Files folder
  switchLocked(k);
  return true;
}

void StationSwitch::nextFolder() {
  std::lock_guard<std::mutex> ctl(ctlMx_);
  std::vector<bool> pauses;
  {
    std::lock_guard<std::mutex> lk(mx_);
    nextFolderLocked();
    pauses.swap(airPlayQueue_);
  }
  drainAirPlay(pauses);
}

void StationSwitch::nextFolderLocked() {
  const int k = nextEligibleLocked();  // skips disabled inputs and empty Files folders
  if (k >= 0)
    switchLocked(k);
  else if (cur_ < 0)
    enterIdleLocked();  // already silent idle: stay there, label intact
  else
    logf("radio: L2+R2: no other channel to switch to");
}

bool StationSwitch::inputEnabled(FolderKind kind) const {
  std::lock_guard<std::mutex> lk(mx_);
  return kindEnabledLocked(kind);
}

size_t StationSwitch::enabledFolderCount() const {
  std::lock_guard<std::mutex> lk(mx_);
  size_t n = 0;
  for (size_t i = 0; i < lib_.folders().size(); ++i)
    if (folderEligibleLocked(i)) ++n;
  return n;
}

void StationSwitch::setInputEnabled(FolderKind kind, bool on) {
  std::lock_guard<std::mutex> ctl(ctlMx_);
  std::vector<bool> pauses;
  {
    std::lock_guard<std::mutex> lk(mx_);
    setInputEnabledLocked(kind, on);
    pauses.swap(airPlayQueue_);
  }
  drainAirPlay(pauses);
}

void StationSwitch::setInputEnabledLocked(FolderKind kind, bool on) {
  if (size_t(kind) >= 4) return;
  enabled_[size_t(kind)] = on;
  if (cur_ < 0) {
    if (!on) return;  // silent idle and staying that way
    // Re-enabling from silent idle: enter the first eligible folder of this kind at once.
    for (size_t i = 0; i < lib_.folders().size(); ++i)
      if (lib_.folders()[i].kind == kind && folderEligibleLocked(i)) {
        switchLocked(int(i));
        break;
      }
    return;  // no folder of this kind can play: stay silently idle
  }
  if (on) return;  // enabling another input never yanks the listener off the current one
  if (lib_.folders()[size_t(cur_)].kind != kind) return;  // leaving a different input: unaffected
  // The active input was disabled: enter() on the next eligible folder stops the old
  // input (Spotify paused in switchLocked, DLNA/AirPlay deactivated, files deactivated
  // there), or there is none left and silent idle stops it instead. Disabling AirPlay
  // itself leaves its sender playing (the receiver's owner tears the session down).
  const bool airPlayOff = kind == FolderKind::AirPlay;
  const int k = nextEligibleLocked();
  if (k >= 0)
    switchLocked(k, airPlayOff);
  else
    enterIdleLocked(airPlayOff);
}

void StationSwitch::next() {
  std::lock_guard<std::mutex> ctl(ctlMx_);
  Controllable* forward = nullptr;  // the receiver: called once mx_ is released
  {
    std::lock_guard<std::mutex> lk(mx_);
    if (cur_ < 0 || size_t(cur_) >= lib_.folders().size()) return;  // silent idle: nothing to skip in
    if (lib_.folders()[size_t(cur_)].isSpotify()) {
      if (spotify_) spotify_->next();
    } else if (lib_.folders()[size_t(cur_)].isAirPlay()) {
      // Only while the sender is connected and takes remote commands (DACP): else nothing answers.
      if (airPlayInfo_.connected && airPlayInfo_.canSkip) forward = airPlay_;  // the sender's "nextitem"
    } else if (!lib_.folders()[size_t(cur_)].isDlna()) {
      // DLNA: transport is the casting app's
      files_.next();
    }
  }
  if (forward) forward->next();
}
void StationSwitch::previous() {
  std::lock_guard<std::mutex> ctl(ctlMx_);
  Controllable* forward = nullptr;  // the receiver: called once mx_ is released
  {
    std::lock_guard<std::mutex> lk(mx_);
    if (cur_ < 0 || size_t(cur_) >= lib_.folders().size()) return;  // silent idle: nothing to skip in
    if (lib_.folders()[size_t(cur_)].isSpotify()) {
      if (spotify_) spotify_->previous();
    } else if (lib_.folders()[size_t(cur_)].isAirPlay()) {
      // Only while the sender is connected and takes remote commands (DACP): else nothing answers.
      if (airPlayInfo_.connected && airPlayInfo_.canSkip) forward = airPlay_;  // the sender's "previtem"
    } else if (!lib_.folders()[size_t(cur_)].isDlna()) {
      files_.previous();
    }
  }
  if (forward) forward->previous();
}
void StationSwitch::setPaused(bool p) {
  std::lock_guard<std::mutex> ctl(ctlMx_);
  std::vector<bool> pauses;
  {
    std::lock_guard<std::mutex> lk(mx_);
    setPausedLocked(p);
    pauses.swap(airPlayQueue_);
  }
  drainAirPlay(pauses);
}

void StationSwitch::setPausedLocked(bool p) {
  userPaused_ = p;  // remembered even in silent idle, and applied when an input is entered
  spotifyPending_.active = false;
  if (cur_ < 0 || size_t(cur_) >= lib_.folders().size()) return;
  // An input the listener paused with Triangle stays paused when the wheel resumes.
  if (lib_.folders()[size_t(cur_)].isSpotify()) {
    if (spotify_) spotify_->setPaused(p);
  } else if (lib_.folders()[size_t(cur_)].isDlna()) {
    if (dlna_) dlna_->setPaused(p || dlnaLocalPaused_);
    showDlna(false);
  } else if (lib_.folders()[size_t(cur_)].isAirPlay()) {
    showAirPlay(false);  // the wheel's pause names it; the sender is paused after mx_ is released
    airPlayQueue_.push_back(p || airPlayLocalPaused_);
  } else {
    files_.setPaused(p || localPaused_);
    showLocal(false);
  }
}

}  // namespace sr
