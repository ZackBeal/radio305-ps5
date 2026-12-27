// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 ZackBeal
#pragma once
// Routes our station between Spotify (folder 0) and the music folders (the "inputs"). L2+R2
// on the wheel picks the next one (nextFolder); from then on next/prev/pause go to that
// folder's source, only its audio reaches the game, and the station's name shows it. Spotify
// is paused while a music folder plays and picks up again when you come back to it.
//
// What the Spotify input shows follows what Spotify can do right now (showSpotify): the song
// (name "Spotify (paused)" while paused), or, with nothing to play, a status line ("Starting...",
// "Offline", "Not signed in", "Spotify stalled", "Nothing playing" + how to connect) with the idle
// picture and no Skip hint.
//
// The DLNA input (opt-in) follows the same shape through showDlna, fed by onDlnaState /
// onDlnaCover from whoever feeds the renderer. This class stays decoupled from the DLNA
// renderer itself: it only sees a controllable, an active flag and the state below.
// The AirPlay input follows the same shape through showAirPlay, fed by onAirPlayState /
// onAirPlayCover from whoever feeds the receiver. This class sees the receiver only as a
// Controllable (next, previous, pause go to the sender), an active flag and the state below;
// Skip is offered while the sender is playing and canSkip (its remote-control link is up).
#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <functional>
#include <limits>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "../audio/pcm_pipeline.hpp"
#include "../sink/sinks.hpp"
#include "controllable.hpp"
#include "file_player.hpp"
#include "music_library.hpp"

namespace sr {

class StationSwitch final : public Controllable {
 public:
  // The make-up gain of each input kind: Spotify, the music (Files and DLNA), and AirPlay.
  struct Gains {
    float spotifyDb = 6.0f;
    float musicDb = 0.0f;
    float airplayDb = 6.0f;
  };
  // Whoever shows the station in the game (NativeSink). Any may be empty.
  struct Display {
    std::function<void(const std::string&)> setName;  // the channel's name
    std::function<void(float)> setBoostDb;            // Spotify's or the music's make-up gain
    // a music folder is on: its picture (128x128 RGBA, empty = none) instead of the album art; then
    // each song's own embedded cover, or the folder's picture again for a song without one
    std::function<void(const std::vector<uint8_t>&)> folderPicture;
    std::function<void(bool)> setSkippable;  // false: nothing to skip (the Skip hint goes)
    // The wheel's skip and Triangle pause hints together. Overrides, or setControlsFn when the display
    // is a plain struct of callbacks; neither set: the skip part goes to setSkippable.
    // Note: StationSwitch keeps its Display by value, so a derived override is sliced away there.
    std::function<void(bool, PauseAction)> setControlsFn;
    virtual void setControls(bool skippable, PauseAction pause) {
      if (setControlsFn)
        setControlsFn(skippable, pause);
      else if (setSkippable)
        setSkippable(skippable);
    }
  };
  // What the DLNA renderer is doing right now, as far as the wheel shows.
  struct DlnaInfo {
    bool playing = false;
    bool paused = false;
    std::string title;
    std::string artist;
  };
  // A cover picture: 128x128 RGBA bytes, empty = none (the DLNA cover's shape).
  using CoverImage = std::vector<uint8_t>;
  // What the AirPlay receiver is doing right now, as far as the wheel shows.
  struct AirPlayInfo {
    bool connected = false;
    bool playing = false;
    bool paused = false;
    std::string title;
    std::string artist;
    std::string album;
    bool canSkip = false;  // the sender takes remote commands (DACP): Skip is offered while playing
  };
  StationSwitch(const MusicLibrary& lib, FilePlayer& files, PcmPipeline& pipe, std::vector<MetadataSink*> outs,
                Display display, Gains gains, std::string spotifyCoverPath);
  ~StationSwitch();
  // The file the current channel's name is written to on every switch (MusicLibrary::startFolder
  // reads it back at the next start). Empty = not remembered.
  void setRememberPath(std::string path) { rememberPath_ = std::move(path); }
  // For a song with no picture of its own and none in its folder: the cover's encoded bytes from
  // elsewhere (OnlineCovers), on the art thread. Set before start().
  using CoverLookup = std::function<bool(const std::string& artist, const std::string& title, std::vector<uint8_t>& image)>;
  void setCoverLookup(CoverLookup f) {
    std::lock_guard<std::mutex> l(artMx_);
    lookup_ = std::move(f);
  }

  // Line 3 of "Nothing playing": how to start Spotify here (e.g. In Spotify, play on "Radio 305").
  void setConnectHint(std::string h) { connectHint_ = std::move(h); }
  // Spotify's controls (SoloistLink or the bridge) and whether its audio is let through.
  void setSpotify(Controllable* c, std::atomic<bool>* netMuted);
  // The DLNA renderer's controls and whether its input is the tuned one (setActive receives
  // true exactly while a DLNA folder is current). deviceName is shown in "Cast to ...".
  // Set before start(), like setSpotify.
  void setDlna(Controllable* c, std::function<void(bool)> setActive, std::string deviceName = "Radio 305");
  void onDlnaState(const DlnaInfo& info);                     // the renderer's playback state
  void onDlnaCover(const std::vector<uint8_t>& rgba);          // its current picture (empty = none)
  bool dlnaActive() const {
    std::lock_guard<std::mutex> lk(mx_);
    return cur_ >= 0 && size_t(cur_) < lib_.folders().size() && lib_.folders()[size_t(cur_)].isDlna();
  }
  // The AirPlay receiver's controls (next/previous/pause go to the sender), its active flag
  // (receives true exactly while an AirPlay folder is current), and the name shown in
  // "pick ..." while waiting. Pass nullptr, nullptr to unbind (before the receiver is destroyed).
  // A different receiver (or none) inherits neither the listener's AirPlay hold nor the last one's
  // state. Set before start(), like setDlna; may also be called live.
  void setAirPlay(Controllable* control, std::function<void(bool)> setActive,
                  std::string displayName = "AirPlay");
  void onAirPlayState(const AirPlayInfo& info);                 // the receiver's playback state
  void onAirPlayCover(const CoverImage& rgba);                  // its current picture (empty = none)
  bool airPlayActive() const {
    std::lock_guard<std::mutex> lk(mx_);
    return cur_ >= 0 && size_t(cur_) < lib_.folders().size() && lib_.folders()[size_t(cur_)].isAirPlay();
  }
  // Give this to the Spotify side instead of the real sinks.
  MetadataSink& spotifyMeta() { return spotifyMeta_; }
  // FilePlayer's track callback. folder: the FilePlayer's folder index for this song (-1 = not
  // known); a song from a folder that is no longer current is dropped.
  void onFileTrack(const NowPlaying& np, int folder = -1);

  // Thread-safety: the public calls below may be made from any thread (the wheel, the settings
  // worker, the receivers' sessions). Lock order: ctlMx_, then mx_; the AirPlay receiver is
  // only called with mx_ released, since its callbacks re-enter onAirPlayState (takes mx_).
  void start(int k);  // the folder to start on (no Spotify pause/flush)
  // Switch to folder index: false if out of bounds, its input is disabled, or it is an
  // empty Files folder (as nextFolder skips them); true if selected, or already active.
  bool selectFolder(size_t index);
  void nextFolder();  // L2+R2: the next channel that can play (wraps; empty folders skipped)
  // Live per-input toggles (Files / Spotify / Dlna / AirPlay), by FolderKind. Disabling the active
  // input switches to the next eligible folder, or to silent idle when none is left;
  // enabling a kind while silent-idle enters its first eligible folder at once.
  void setInputEnabled(FolderKind kind, bool on);
  bool inputEnabled(FolderKind kind) const;
  size_t enabledFolderCount() const;  // folders that could be entered right now
  // The make-up gains (live-changeable): each clamped to [-24, 18] dB; a NaN leaves that input's
  // gain as it is. The active input's gain is applied at once. The AirPlay gain defaults to NaN,
  // so two-argument callers change Spotify and the music only.
  void setGains(float spotifyDb, float musicDb,
                float airplayDb = std::numeric_limits<float>::quiet_NaN());
  size_t activeFolder() const;
  int folder() const {
    std::lock_guard<std::mutex> lk(mx_);
    return cur_;
  }
  bool spotifyActive() const {
    std::lock_guard<std::mutex> lk(mx_);
    return cur_ >= 0 && size_t(cur_) < lib_.folders().size() && lib_.folders()[size_t(cur_)].isSpotify();
  }

  // Controllable: the wheel's next / previous, and pause
  void next() override;
  void previous() override;
  void setPaused(bool p) override;
  // Triangle: pauses or resumes the tuned input only. Spotify: its own pause (the Soloist echo confirms
  // it); Local, DLNA, AirPlay: a hold in that input's own flag. Triangle never writes the wheel's pause
  // (userPaused_), so while the wheel's pause is on, Triangle cannot release it. Silent idle: no-op.
  void togglePaused() override;
  // Tests: the clock behind the Spotify pending pause (ms). Default: the steady clock.
  void setClockForTest(std::function<int64_t()> clockMs);
  // Expires an unconfirmed Spotify Triangle intent that has run out and repaints Spotify's own state. No
  // Soloist event is needed, so a caller on a timer can call it at any rate.
  void reconcilePending();

 private:
  class SpotifyMeta final : public MetadataSink {
   public:
    explicit SpotifyMeta(StationSwitch& s) : s_(s) {}
    void onNowPlaying(const NowPlaying& np) override;
    void onPlaybackState(bool playing) override;
    void onCoverArt(const std::vector<uint8_t>& rgba) override;
    void onLink(SourceLink link) override;

   private:
    StationSwitch& s_;
  };
  void enter(int k, bool announce);
  void showSpotify(bool force);  // mx_ held, the Spotify input on
  void showDlna(bool force);     // mx_ held, the DLNA input on
  void showAirPlay(bool force);  // mx_ held, the AirPlay input on
  // mx_ held: the Local (Files) input's name, pause hint and, when repaintCover, its cached song.
  void showLocal(bool repaintCover);
  // mx_ held: Spotify's playing state as the wheel shows it, including a pending Triangle intent.
  // Clears an expired intent.
  bool spotifyEffectivePlayingLocked(int64_t now);
  int64_t nowLocked() const;  // mx_ held: the clock (setClockForTest, else steady)
  // mx_ held: the Triangle toggle for the tuned input. True when the caller must flush after releasing
  // mx_ (a pause of DLNA or AirPlay).
  bool togglePausedLocked();
  // The *Locked bodies of the public calls: mx_ held, ctlMx_ held by the caller. AirPlay pauses
  // they need are queued in airPlayQueue_ and drained by the caller after mx_ is released.
  void startLocked(int k);
  bool selectFolderLocked(size_t index);
  void nextFolderLocked();
  void setInputEnabledLocked(FolderKind kind, bool on);
  void setPausedLocked(bool p);
  // mx_ held: the AirPlay input is being left. inputOff (the input itself is disabled): the sender
  // is not paused, and no resume is armed.
  void pauseAirPlayForLeaveLocked(bool inputOff);
  void drainAirPlay(std::vector<bool>& pauses);          // ctlMx_ held, mx_ released
  bool kindEnabledLocked(FolderKind kind) const;          // mx_ held
  bool folderEligibleLocked(size_t i) const;              // mx_ held: kind on and able to play
  int firstEligibleLocked() const;                        // mx_ held: -1 when none is eligible
  int nextEligibleLocked() const;                         // mx_ held: next after cur_ (first when idle)
  // mx_ held: silent idle, cur_ = -1. airPlayOff: the AirPlay input is being disabled, so the
  // sender is left playing (see pauseAirPlayForLeaveLocked).
  void enterIdleLocked(bool airPlayOff = false);
  // mx_ held: k eligible, enter it (pause/flush/remember). airPlayOff as for enterIdleLocked.
  void switchLocked(int k, bool airPlayOff = false);
  void runArt();  // the songs' embedded covers, off the audio threads (latest song wins)

  const MusicLibrary& lib_;
  FilePlayer& files_;
  PcmPipeline& pipe_;
  std::vector<MetadataSink*> outs_;
  Display display_;
  std::string rememberPath_;
  Gains gains_;
  std::string spotifyCoverPath_;
  SpotifyMeta spotifyMeta_{*this};

  // Taken before mx_ by every public call that can reach the AirPlay receiver. It also keeps
  // airPlay_ alive for the call: setAirPlay(nullptr, nullptr) waits for an in-flight call.
  std::mutex ctlMx_;
  mutable std::mutex mx_;
  int cur_ = 0;  // -1 = silent idle (allDisabled_, no folder entered)
  bool enabled_[4] = {true, true, true, true};  // by FolderKind (Files, Spotify, Dlna, AirPlay), under mx_
  bool allDisabled_ = false;              // cur_ < 0: every input is off or has nothing to play
  Controllable* spotify_ = nullptr;
  Controllable* dlna_ = nullptr;
  std::function<void(bool)> dlnaSetActive_;
  std::string dlnaDeviceName_ = "Radio 305";
  DlnaInfo dlnaInfo_;
  std::vector<uint8_t> dlnaCover_;
  Controllable* airPlay_ = nullptr;        // written under ctlMx_ and mx_, read under ctlMx_
  std::function<void(bool)> airPlaySetActive_;
  std::string airPlayDeviceName_ = "AirPlay";
  AirPlayInfo airPlayInfo_;
  CoverImage airPlayCover_;
  bool resumeAirPlay_ = false;             // mx_: we paused the sender on the way out; resume on return
  std::vector<bool> airPlayQueue_;         // mx_: setPaused values for airPlay_, sent after mx_ is released
  std::atomic<bool>* netMuted_ = nullptr;
  bool userPaused_ = false;      // setPaused(true); written only by setPaused
  bool spotifyPlaying_ = false;  // Soloist's last playback_state
  bool resumeSpotify_ = false;   // we paused it when leaving folder 0
  bool haveSpotifyNp_ = false;
  NowPlaying spotifyNp_;
  std::vector<uint8_t> spotifyCover_;
  SourceLink link_ = SourceLink::Ready;  // sources without a link (the PC bridge) never change it
  std::string connectHint_ = "Pick this console in Spotify";
  std::string shownName_, shownText_;    // what showSpotify last sent (sent again only on a change)
  int shownPic_ = 0;                     // 0 none yet, 1 the idle picture, 2 album art
  // Triangle pauses, each held by its own input (never written into userPaused_).
  bool localPaused_ = false;             // the Local (Files) input
  bool dlnaLocalPaused_ = false;         // the DLNA input
  bool airPlayLocalPaused_ = false;      // the AirPlay input; outlives the sender, cleared on unbind
  // A Spotify pause or play asked for by Triangle, shown until Soloist's echo confirms it (or it expires).
  struct PendingSpotifyPause {
    bool active = false;
    bool wantPaused = false;
    int64_t atMs = 0;
  };
  PendingSpotifyPause spotifyPending_;
  static constexpr int64_t kSpotifyPendingMs = 3000;
  std::function<int64_t()> clockMs_;     // null: the steady clock
  NowPlaying localNp_;                   // the last song of the Local input ...
  bool haveLocalNp_ = false;             // ... whether it has a title ...
  int localNpFolder_ = -1;               // ... and the folder it belongs to

  std::mutex artMx_;  // taken after mx_ when both are needed
  std::condition_variable artCv_;
  CoverLookup lookup_;
  std::string artPath_, artArtist_, artTitle_;
  int artFolder_ = -1;
  uint64_t artSeq_ = 0, artDone_ = 0;
  bool artStop_ = false;
  std::thread artThread_;
};

}  // namespace sr
