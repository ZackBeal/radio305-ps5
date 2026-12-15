// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 ZackBeal
// Music folders next to Spotify: decoders + tags, the folder list, and the
// Spotify <-> folder switch (controls, labels, audio).
#include <sys/stat.h>
#include <unistd.h>

#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "art/cover_art.hpp"
#include "audio/pcm_pipeline.hpp"
#include "platform/platform.hpp"
#include "source/audio_decoder.hpp"
#include "source/file_player.hpp"
#include "source/music_library.hpp"
#include "art/no_artwork.hpp"
#include "source/station_switch.hpp"

using namespace sr;
using namespace std::chrono_literals;

static int g_fail = 0;
#define CHECK(c)                                                    \
  do {                                                              \
    if (!(c)) {                                                     \
      std::fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); \
      ++g_fail;                                                     \
    }                                                               \
  } while (0)

static std::string g_assets;

static void copyFile(const std::string& a, const std::string& b) {
  std::string d;
  CHECK(readFile(a, d));
  FILE* f = std::fopen(b.c_str(), "wb");
  std::fwrite(d.data(), 1, d.size(), f);
  std::fclose(f);
}
static void writeText(const std::string& p, const std::string& t) {
  FILE* f = std::fopen(p.c_str(), "w");
  std::fputs(t.c_str(), f);
  std::fclose(f);
}

static void testDecoders() {
  struct Case {
    const char* file;
    uint32_t rate, ch;
    const char *title, *artist;
  } cases[] = {
      {"a.mp3", 44100, 2, "Sine Song", "Test Artist"},
      {"b.flac", 48000, 1, "Flac Title", "Flac Artist"},
      {"c.ogg", 22050, 2, "Ogg Title", "Ogg Artist"},
      {"Wav Artist - Wav Title.wav", 32000, 2, "", ""},
  };
  for (const auto& c : cases) {
    std::string err;
    auto d = AudioDecoder::open(g_assets + "/" + c.file, true, err);
    CHECK(d != nullptr);
    if (!d) continue;
    CHECK(d->rate() == c.rate);
    CHECK(d->channels() == c.ch);
    CHECK(d->title == c.title);
    CHECK(d->artist == c.artist);
    std::vector<int16_t> buf(4096 * d->channels());
    size_t total = 0;
    int peak = 0;
    while (size_t n = d->read(buf.data(), 4096)) {
      total += n;
      for (size_t i = 0; i < n * d->channels(); ++i) peak = std::max(peak, std::abs(int(buf[i])));
    }
    CHECK(std::fabs(double(total) / c.rate - 1.0) < 0.06);  // 1 s of audio
    CHECK(peak > 1000);
    CHECK(d->seek(c.rate / 2));
    CHECK(d->read(buf.data(), 16) == 16);
  }
  std::string t, a;
  titleFromFileName("/x/Wav Artist - Wav Title.wav", t, a);
  CHECK(t == "Wav Title" && a == "Wav Artist");
  titleFromFileName("/x/plain.mp3", t, a);
  CHECK(t == "plain" && a.empty());
  CHECK(isAudioFile("x.MP3") && isAudioFile("y.Flac") && !isAudioFile("cover.jpg") && !isAudioFile("mp3"));
  std::string e2;
  CHECK(AudioDecoder::open(g_assets + "/missing.mp3", true, e2) == nullptr);
}

static void testId3() {
  // ID3v2.4: a big picture frame first, then UTF-16 title and ISO-8859-1 artist.
  std::vector<uint8_t> tag;
  auto frame = [&](const char* id, const std::vector<uint8_t>& body) {
    tag.insert(tag.end(), id, id + 4);
    const uint32_t n = uint32_t(body.size());
    tag.push_back(uint8_t((n >> 21) & 0x7F)), tag.push_back(uint8_t((n >> 14) & 0x7F)),
        tag.push_back(uint8_t((n >> 7) & 0x7F)), tag.push_back(uint8_t(n & 0x7F));
    tag.push_back(0), tag.push_back(0);
    tag.insert(tag.end(), body.begin(), body.end());
  };
  frame("APIC", std::vector<uint8_t>(200000, 0x55));
  frame("TIT2", {1, 0xFF, 0xFE, 'H', 0, 0xE9, 0, 'l', 0, 'l', 0, 'o', 0, 0x3D, 0xD8, 0xB5, 0xDC});  // Héllo + U+1F4B5 (surrogate pair)
  frame("TPE1", {0, 'B', 0xE4, 'n', 'd'});                                                         // Bänd
  std::vector<uint8_t> f = {'I', 'D', '3', 4, 0, 0};
  const uint32_t n = uint32_t(tag.size());
  f.push_back(uint8_t((n >> 21) & 0x7F)), f.push_back(uint8_t((n >> 14) & 0x7F)), f.push_back(uint8_t((n >> 7) & 0x7F)),
      f.push_back(uint8_t(n & 0x7F));
  f.insert(f.end(), tag.begin(), tag.end());
  std::string t, a;
  readId3(f.data(), f.size(), t, a);
  CHECK(t == "H\xC3\xA9llo\xF0\x9F\x92\xB5");
  CHECK(a == "B\xC3\xA4nd");
  std::string t2, a2;
  readId3(f.data(), 40, t2, a2);  // truncated: no crash, nothing found
  CHECK(t2.empty() && a2.empty());
}

static std::string makeRadio() {
  char tmpl[] = "/tmp/sr_music_XXXXXX";
  const std::string root = mkdtemp(tmpl);
  const std::string r = root + "/radio";
  mkdir(r.c_str(), 0777);
  mkdir((r + "/Chill").c_str(), 0777);
  mkdir((r + "/Empty").c_str(), 0777);
  mkdir((r + "/Spotify").c_str(), 0777);
  mkdir((r + "/covers").c_str(), 0777);
  copyFile(g_assets + "/a.mp3", r + "/a.mp3");
  copyFile(g_assets + "/b.flac", r + "/Chill/b.flac");
  copyFile(g_assets + "/c.ogg", r + "/Chill/c.ogg");
  copyFile(g_assets + "/../cover_src.jpg", r + "/Chill/cover.jpg");
  writeText(r + "/Chill/station.txt", "# my station\n\n  Chill|Vibes  \n");
  writeText(r + "/Spotify/station.txt", "My Spotify\n");
  writeText(r + "/Empty/readme.txt", "no music here");
  writeText(r + "/radio.txt", "mode=car\nshuffle=0\nvolume=100\n");
  return r;
}

static void testLibrary(const std::string& r) {
  MusicLibrary lib;
  lib.scan(r, {"/nonexistent/usb0/radio"}, "Spotify", {});
  const auto& f = lib.folders();
  CHECK(f.size() == 3);
  if (f.size() != 3) return;
  CHECK(f[0].isSpotify() && f[0].shown == "My Spotify" && f[0].tracks.empty() && f[0].cover.empty());
  CHECK(f[1].name == "Local" && f[1].shown == "Local" && f[1].tracks.size() == 1);
  CHECK(f[2].name == "Chill" && f[2].shown == "Chill|Vibes" && f[2].tracks.size() == 2);
  CHECK(f[2].cover.size() == kIconBytes);
  CHECK(!lib.settings().shuffle && lib.settings().tags);
  // the input to start on: the one remembered by name, if it can still play; else Spotify
  const std::string last = r + "/last-channel.txt";
  CHECK(lib.startFolder("") == 0 && lib.startFolder(last) == 0);
  writeText(last, "Chill|Vibes\n");
  CHECK(lib.startFolder(last) == 2);
  writeText(last, "Gone\n");
  CHECK(lib.startFolder(last) == 0);
  std::remove(last.c_str());
  // The last album art stands in for the Spotify folder's picture.
  MusicLibrary lib2;
  std::vector<uint8_t> art(kIconBytes, 7);
  rmdir((r + "/Spotify").c_str());
  std::remove((r + "/Spotify/station.txt").c_str());
  rmdir((r + "/Spotify").c_str());
  lib2.scan(r, {}, "Spotify", art);
  CHECK(lib2.folders()[0].shown == "Spotify" && lib2.folders()[0].cover == art);
  // local_name: the songs right in radio/ under another name
  MusicLibrary lib3;
  lib3.setRootName("Mine");
  lib3.scan(r, {}, "Spotify", {});
  CHECK(lib3.folders().size() == 3 && lib3.folders()[1].name == "Mine" && lib3.folders()[1].shown == "Mine");
}

struct RecMeta : MetadataSink {
  std::mutex mx;
  std::vector<NowPlaying> np;
  std::vector<bool> playback;
  std::vector<uint8_t> lastCover;
  int covers = 0;
  void onNowPlaying(const NowPlaying& n) override {
    std::lock_guard<std::mutex> lk(mx);
    np.push_back(n);
  }
  void onPlaybackState(bool playing) override {
    std::lock_guard<std::mutex> lk(mx);
    playback.push_back(playing);
  }
  void onCoverArt(const std::vector<uint8_t>& rgba) override {
    std::lock_guard<std::mutex> lk(mx);
    ++covers;
    lastCover = rgba;
  }
  NowPlaying last() {
    std::lock_guard<std::mutex> lk(mx);
    return np.empty() ? NowPlaying{} : np.back();
  }
  size_t npCount() {
    std::lock_guard<std::mutex> lk(mx);
    return np.size();
  }
  bool lastPlayback() {
    std::lock_guard<std::mutex> lk(mx);
    return !playback.empty() && playback.back();
  }
  std::vector<uint8_t> coverBytes() {
    std::lock_guard<std::mutex> lk(mx);
    return lastCover;
  }
};
struct RecSpotify : Controllable {
  std::atomic<int> nexts{0}, prevs{0}, pauses{0}, plays{0};
  void next() override { ++nexts; }
  void previous() override { ++prevs; }
  void setPaused(bool p) override { ++(p ? pauses : plays); }
};

template <class F>
static bool waitFor(F f) {
  for (int i = 0; i < 300; ++i) {
    if (f()) return true;
    std::this_thread::sleep_for(10ms);
  }
  return false;
}

static void testSwitch(const std::string& r) {
  MusicLibrary lib;
  lib.scan(r, {}, "Spotify", {});  // shuffle=0: songs in name order
  PcmPipeline pipe(48000, {48000, 2});
  RecMeta out;
  std::atomic<bool> running{true}, muted{false};
  StationSwitch* swp = nullptr;
  FilePlayer files(lib, [&](const NowPlaying& np) {
    if (swp) swp->onFileTrack(np);
  });
  StationSwitch sw(lib, files, pipe, {&out}, {}, {}, "");
  swp = &sw;
  RecSpotify sp;
  sw.setSpotify(&sp, &muted);
  sw.start(0);
  std::thread ft([&] { files.run(pipe, running); });
  std::atomic<uint64_t> pulled{0};
  std::atomic<int> peak{0};
  std::thread consumer([&] {  // the game pulling audio
    std::vector<int16_t> buf(960 * 2);
    while (running) {
      const size_t n = pipe.pullAvailable(buf.data(), 960);
      pulled += n;
      for (size_t i = 0; i < n * 2; ++i) peak = std::max(peak.load(), std::abs(int(buf[i])));
      std::this_thread::sleep_for(5ms);
    }
  });

  // On Spotify: its track shows, nothing from the files plays.
  sw.spotifyMeta().onNowPlaying({"Spotify Song", "Spotify Artist", "", "", "spotify:track:1", 0});
  sw.spotifyMeta().onPlaybackState(true);
  CHECK(out.last().title == "Spotify Song");
  CHECK(!muted);
  std::this_thread::sleep_for(150ms);
  CHECK(pulled == 0);
  sw.next();
  CHECK(sp.nexts == 1);

  // L3 -> folder 2: Spotify pauses, its audio is muted, the folder's first song plays.
  sw.selectFolder(2);
  CHECK(sp.pauses == 1);
  CHECK(muted);
  CHECK(waitFor([&] { return out.last().title == "Flac Title"; }));
  CHECK(out.last().album == "Chill|Vibes");
  CHECK(waitFor([&] { return pulled > 9600; }));
  CHECK(peak > 1000);
  sw.spotifyMeta().onNowPlaying({"Changed On Phone", "", "", "", "spotify:track:2", 0});  // hidden while away
  CHECK(out.last().title != "Changed On Phone");
  sw.next();  // the folder's next song, not Spotify's
  CHECK(sp.nexts == 1);
  CHECK(waitFor([&] { return out.last().title == "Ogg Title"; }));

  // Back to Spotify: it resumes, and its current track is shown again.
  sw.selectFolder(0);
  CHECK(sp.plays == 1);
  CHECK(!muted);
  CHECK(out.last().title == "Changed On Phone");

  // Radio Off on a folder, then switching: Spotify is not resumed behind the user's back.
  sw.selectFolder(1);
  CHECK(sp.pauses == 2);
  sw.setPaused(true);
  sw.selectFolder(0);
  CHECK(sp.plays == 1);
  sw.selectFolder(5);  // out of range: ignored
  CHECK(sw.folder() == 0);

  // L2+R2 (nextFolder): every channel in turn, back to Spotify; the choice is remembered.
  const std::string mem = r + "/last-channel.txt";
  sw.setRememberPath(mem);
  sw.setPaused(false);
  sw.nextFolder();
  CHECK(sw.folder() == 1);
  sw.nextFolder();
  CHECK(sw.folder() == 2);
  CHECK(lib.startFolder(mem) == 2);
  sw.nextFolder();
  CHECK(sw.folder() == 0 && !muted);
  CHECK(lib.startFolder(mem) == 0);

  running = false;
  ft.join();
  consumer.join();
}

// What the Spotify input shows in each state: status lines + the idle picture + no Skip while
// there's nothing to play, the song + its art otherwise, "(paused)" in the name; nothing is sent
// again unless it changed.
static void testSpotifyStates(const std::string& r) {
  MusicLibrary lib;
  lib.scan(r, {}, "Spotify", {});
  PcmPipeline pipe(48000, {48000, 2});
  RecMeta out;
  FilePlayer files(lib, nullptr);
  std::string name;
  int names = 0, idlePics = 0, otherPics = 0;
  bool skippable = true;
  StationSwitch::Display d;
  d.setName = [&](const std::string& n) { name = n, ++names; };
  d.folderPicture = [&](const std::vector<uint8_t>& p) { ++(p == idlePicture() ? idlePics : otherPics); };
  d.setSkippable = [&](bool on) { skippable = on; };
  StationSwitch sw(lib, files, pipe, {&out}, std::move(d), {}, "");
  sw.setConnectHint("In Spotify, play on \"Radio 305\"");
  std::atomic<bool> muted{false};
  RecSpotify sp;
  sw.setSpotify(&sp, &muted);
  MetadataSink& m = sw.spotifyMeta();
  m.onLink(SourceLink::Connecting);
  sw.start(0);
  CHECK(name == "Spotify" && out.last().title == "Starting..." && !skippable && idlePics == 2);  // (once before start)
  m.onLink(SourceLink::Offline);
  CHECK(out.last().title == "Offline" && out.last().artist == "Soloist isn't running" && idlePics == 2);
  m.onLink(SourceLink::SignedOut);
  CHECK(out.last().title == "Not signed in");
  m.onLink(SourceLink::Ready);
  CHECK(out.last().title == "Nothing playing" && out.last().artist == "In Spotify, play on \"Radio 305\"");
  const size_t sent = out.np.size();
  m.onLink(SourceLink::Ready);
  m.onPlaybackState(false);
  CHECK(out.np.size() == sent && name == "Spotify");  // nothing changed: nothing sent
  // a song: its lines, Skip back; the picture waits for its art
  m.onNowPlaying({"Song", "Artist", "", "", "spotify:track:1", 0});
  m.onPlaybackState(true);
  CHECK(out.last().title == "Song" && out.last().artist == "Artist" && skippable && name == "Spotify");
  CHECK(out.covers == 0);
  m.onCoverArt(std::vector<uint8_t>(kIconBytes, 9));
  CHECK(out.covers == 1 && idlePics == 2);
  // paused: the name says so, the song stays (sent once, not again)
  const size_t before = out.np.size();
  m.onPlaybackState(false);
  CHECK(name == "Spotify (paused)" && out.np.size() == before);
  m.onPlaybackState(true);
  CHECK(name == "Spotify");
  // Soloist drops: the status, the idle picture; back: the song and its art again
  m.onLink(SourceLink::Connecting);
  CHECK(out.last().title == "Starting..." && idlePics == 3 && !skippable);
  m.onLink(SourceLink::Ready);
  CHECK(out.last().title == "Song" && out.covers == 2 && skippable);
  // nothing loaded any more: no stale song, the idle picture
  m.onNowPlaying(NowPlaying{});
  CHECK(out.last().title == "Nothing playing" && idlePics == 4 && !skippable && otherPics == 0);
}

// The DLNA folder: appended after the scan, named (or "DLNA" by default), remembered by
// startFolder like any other input. addDlnaFolder returns false without mutating folders_
// on a shown-name collision, on a second DLNA folder, or past kMaxFolders.
static void testDlnaLibrary(const std::string& r) {
  MusicLibrary lib;
  lib.scan(r, {}, "Spotify", {});
  CHECK(lib.folders().size() == 3);
  if (lib.folders().size() != 3) return;
  // Shown-name collisions are rejected before any DLNA folder exists (the scanned
  // folders show as "Spotify" -- testLibrary removed Spotify/station.txt --, "Local"
  // and "Chill|Vibes"); nothing is mutated.
  CHECK(!lib.addDlnaFolder("Local"));
  CHECK(!lib.addDlnaFolder("Spotify"));
  CHECK(!lib.addDlnaFolder("Chill|Vibes"));
  CHECK(lib.folders().size() == 3);
  CHECK(lib.addDlnaFolder("DLNA"));
  CHECK(lib.folders().size() == 4 && lib.folders()[3].isDlna() && lib.folders()[3].kind == FolderKind::Dlna);
  CHECK(lib.folders()[3].name == "DLNA" && lib.folders()[3].shown == "DLNA" && lib.folders()[3].tracks.empty());
  // A second DLNA folder is rejected whatever name it is given ("" means "DLNA").
  CHECK(!lib.addDlnaFolder("DLNA"));
  CHECK(!lib.addDlnaFolder(""));
  CHECK(!lib.addDlnaFolder());
  CHECK(!lib.addDlnaFolder("Living Room"));
  CHECK(lib.folders().size() == 4);
  const std::string last = r + "/last-channel-dlna.txt";
  writeText(last, "DLNA\n");  // restored from the remembered channel, like the others
  CHECK(lib.startFolder(last) == 3);
  writeText(last, "Living Room\n");
  CHECK(lib.startFolder(last) == 0);
  writeText(last, "Gone\n");
  CHECK(lib.startFolder(last) == 0);
  std::remove(last.c_str());
}

// The default/empty DLNA name colliding with a *Files* folder shown as "DLNA" is a
// shown-name collision (no DLNA folder exists yet), so it is rejected too; a different
// shown name is still accepted.
static void testDlnaShownCollisionDefault() {
  char tmpl[] = "/tmp/sr_dlna_shown_XXXXXX";
  const std::string root = mkdtemp(tmpl);
  const std::string r = root + "/radio";
  mkdir(r.c_str(), 0777);
  mkdir((r + "/DLNA").c_str(), 0777);
  copyFile(g_assets + "/a.mp3", r + "/DLNA/a.mp3");
  MusicLibrary lib;
  lib.scan(r, {}, "Spotify", {});  // 0 Spotify, 1 a music folder shown as "DLNA"
  CHECK(lib.folders().size() == 2 && !lib.folders()[1].isDlna() && lib.folders()[1].shown == "DLNA");
  if (lib.folders().size() != 2) {
    std::system(("rm -rf '" + root + "'").c_str());
    return;
  }
  CHECK(!lib.addDlnaFolder(""));
  CHECK(!lib.addDlnaFolder("DLNA"));
  CHECK(!lib.addDlnaFolder());
  CHECK(lib.folders().size() == 2);
  CHECK(lib.addDlnaFolder("Living Room"));
  CHECK(lib.folders().size() == 3 && lib.folders()[2].isDlna() && lib.folders()[2].shown == "Living Room");
  std::system(("rm -rf '" + root + "'").c_str());
}

// A library already at kMaxFolders (here: Spotify + 15 music folders) rejects the
// DLNA folder without mutating the list.
static void testDlnaFolderFull() {
  char tmpl[] = "/tmp/sr_dlna_full_XXXXXX";
  const std::string root = mkdtemp(tmpl);
  const std::string r = root + "/radio";
  mkdir(r.c_str(), 0777);
  for (int i = 0; i + 1 < int(MusicLibrary::kMaxFolders); ++i) {
    const std::string dir = r + "/F" + std::to_string(i);
    mkdir(dir.c_str(), 0777);
    copyFile(g_assets + "/a.mp3", dir + "/a.mp3");
  }
  MusicLibrary lib;
  lib.scan(r, {}, "Spotify", {});
  CHECK(lib.folders().size() == MusicLibrary::kMaxFolders);
  CHECK(!lib.addDlnaFolder("DLNA"));
  CHECK(!lib.addDlnaFolder("Living Room"));
  CHECK(lib.folders().size() == MusicLibrary::kMaxFolders);
  for (const auto& f : lib.folders()) CHECK(!f.isDlna());
  std::system(("rm -rf '" + root + "'").c_str());
}

// The DLNA input in the switch: Spotify -> Local -> DLNA -> Spotify by L2+R2, the waiting
// and playing lines, its cover, "(paused)", no-op skips, and deactivation + flush on the
// way out. (No FilePlayer thread: folder tracks are announced by hand where that matters.)
static void testDlnaSwitch() {
  char tmpl[] = "/tmp/sr_dlna_XXXXXX";
  const std::string root = mkdtemp(tmpl);
  const std::string r = root + "/radio";
  mkdir(r.c_str(), 0777);
  copyFile(g_assets + "/a.mp3", r + "/a.mp3");  // songs right in radio/: the Local input

  MusicLibrary lib;
  lib.scan(r, {}, "Spotify", {});  // 0 Spotify, 1 Local
  CHECK(lib.addDlnaFolder("DLNA"));  // 2 DLNA (before FilePlayer sizes its places)
  CHECK(lib.folders().size() == 3 && lib.folders()[2].isDlna());
  if (lib.folders().size() != 3) {
    std::system(("rm -rf '" + root + "'").c_str());
    return;
  }

  PcmPipeline pipe(48000, {48000, 2});
  RecMeta out;
  std::atomic<bool> muted{false}, dlnaOn{false};
  std::atomic<int> dlnaActiveCalls{0};
  std::string name;
  float boost = 99.0f;
  int idlePics = 0, otherPics = 0;
  bool skippable = true;
  std::vector<uint8_t> lastFolderPic;
  StationSwitch::Display d;
  d.setName = [&](const std::string& n) { name = n; };
  d.setBoostDb = [&](float b) { boost = b; };
  d.folderPicture = [&](const std::vector<uint8_t>& p) {
    ++(p == idlePicture() ? idlePics : otherPics);
    lastFolderPic = p;
  };
  d.setSkippable = [&](bool on) { skippable = on; };
  FilePlayer files(lib, nullptr);
  StationSwitch sw(lib, files, pipe, {&out}, std::move(d), {6.0f, -2.0f}, "");
  RecSpotify sp, dl;
  const std::string mem = r + "/last-channel.txt";
  sw.setRememberPath(mem);
  sw.setSpotify(&sp, &muted);
  sw.setDlna(&dl, [&](bool on) { dlnaOn = on; ++dlnaActiveCalls; });  // device name defaults to "Radio 305"
  CHECK(!dlnaOn && dlnaActiveCalls == 1 && !sw.dlnaActive());         // told at once: not the tuned input
  sw.start(0);
  CHECK(sw.folder() == 0 && sw.spotifyActive() && !sw.dlnaActive() && !muted && boost == 6.0f);
  sw.spotifyMeta().onNowPlaying({"Spotify Song", "Spotify Artist", "", "", "spotify:track:1", 0});
  sw.spotifyMeta().onPlaybackState(true);
  CHECK(out.last().title == "Spotify Song" && out.lastPlayback());

  // Spotify -> Local: Spotify pauses, the net is muted, DLNA stays off, the music gain applies.
  sw.nextFolder();
  CHECK(sw.folder() == 1 && sp.pauses == 1 && muted && !dlnaOn && boost == -2.0f);
  CHECK(lib.startFolder(mem) == 1);

  // Local -> DLNA: the renderer is activated, the net muted, "Waiting for cast" with no Skip.
  const int idleBeforeDlna = idlePics;
  const uint64_t flushBeforeDlna = pipe.flushGeneration();
  sw.nextFolder();
  CHECK(sw.folder() == 2 && sw.dlnaActive() && dlnaOn && muted && boost == -2.0f);
  CHECK(pipe.flushGeneration() > flushBeforeDlna);
  CHECK(name == "DLNA" && out.last().title == "Waiting for cast" && out.last().artist == "Cast to \"Radio 305\"");
  CHECK(!skippable && idlePics == idleBeforeDlna + 1 && lastFolderPic == idlePicture());
  CHECK(lib.startFolder(mem) == 2);
  CHECK(dl.plays == 1);  // entering applied the (unpaused) wheel pause state to the renderer

  // A cover cast before any state is stored, not shown; file tracks never show on DLNA.
  const int coversBefore = out.covers;
  const std::vector<uint8_t> castCover{1, 2, 3, 4};
  sw.onDlnaCover(castCover);
  CHECK(out.covers == coversBefore);
  sw.onFileTrack({"File Song", "File Artist", "", "", "/x/a.mp3", 0});
  CHECK(out.last().title == "Waiting for cast");

  // Playing: title and artist show, the stored cover goes out; the same state again resends nothing.
  sw.onDlnaState({true, false, "Cast Title", "Cast Artist"});
  CHECK(out.last().title == "Cast Title" && out.last().artist == "Cast Artist" && out.lastPlayback() && !skippable);
  CHECK(name == "DLNA" && out.covers == coversBefore + 1 && out.coverBytes() == castCover);
  const size_t npBefore = out.npCount();
  sw.onDlnaState({true, false, "Cast Title", "Cast Artist"});
  CHECK(out.npCount() == npBefore && out.covers == coversBefore + 1);

  // An empty cover while playing brings the fallback picture back; a new one goes straight out.
  const int idleBeforeFallback = idlePics;
  sw.onDlnaCover({});
  CHECK(idlePics == idleBeforeFallback + 1 && lastFolderPic == idlePicture() && out.covers == coversBefore + 1);
  const std::vector<uint8_t> castCover2{9, 8, 7};
  sw.onDlnaCover(castCover2);
  CHECK(out.covers == coversBefore + 2 && out.coverBytes() == castCover2);

  // Next/previous are no-ops on DLNA: neither the renderer nor Spotify (nor the files) is told.
  const int dlNexts = dl.nexts, dlPrevs = dl.prevs, spNexts = sp.nexts, spPrevs = sp.prevs;
  sw.next();
  sw.previous();
  CHECK(dl.nexts == dlNexts && dl.prevs == dlPrevs && sp.nexts == spNexts && sp.prevs == spPrevs);
  CHECK(out.last().title == "Cast Title");

  // Paused, by the renderer or by the wheel, names it "(paused)" and reaches the renderer.
  sw.onDlnaState({false, true, "Cast Title", "Cast Artist"});
  CHECK(name == "DLNA (paused)" && !out.lastPlayback());
  const int dlPauses = dl.pauses, dlPlays = dl.plays;
  sw.setPaused(true);
  CHECK(dl.pauses == dlPauses + 1 && name == "DLNA (paused)");
  sw.onDlnaState({true, false, "Cast Title", "Cast Artist"});  // playing, but the wheel paused it
  CHECK(name == "DLNA (paused)" && out.lastPlayback());
  sw.setPaused(false);
  CHECK(dl.plays == dlPlays + 1 && name == "DLNA");

  // DLNA -> Spotify completes the cycle: deactivated, flushed, Spotify resumed and unmuted.
  const uint64_t flushBeforeAway = pipe.flushGeneration();
  const int spPlays = sp.plays;
  sw.nextFolder();
  CHECK(sw.folder() == 0 && !sw.dlnaActive() && !dlnaOn && !muted && boost == 6.0f);
  CHECK(pipe.flushGeneration() > flushBeforeAway && sp.plays == spPlays + 1);
  CHECK(out.last().title == "Spotify Song" && lib.startFolder(mem) == 0);

  // A state reported while away is cached, not shown; file tracks show again on a Files folder.
  sw.onDlnaState({true, false, "Away Title", "Away Artist"});
  CHECK(out.last().title == "Spotify Song");
  sw.nextFolder();  // Spotify -> Local
  CHECK(sw.folder() == 1 && sp.pauses == 2);
  sw.onFileTrack({"File Song", "File Artist", "", "", "", 0});
  CHECK(out.last().title == "File Song");
  sw.nextFolder();  // Local -> DLNA: the cached cast shows at once
  CHECK(sw.folder() == 2 && dlnaOn && out.last().title == "Away Title" && out.last().artist == "Away Artist");

  // Switching DLNA -> a music folder deactivates the renderer and flushes.
  const uint64_t flushBeforeFiles = pipe.flushGeneration();
  sw.selectFolder(1);
  CHECK(sw.folder() == 1 && !dlnaOn && !sw.dlnaActive() && muted && boost == -2.0f);
  CHECK(pipe.flushGeneration() > flushBeforeFiles && lib.startFolder(mem) == 1);

  // Back on DLNA, going idle clears its cover (the fallback picture returns, no art is sent),
  // and a playing cast with no title shows as "DLNA stream".
  sw.selectFolder(2);
  CHECK(sw.folder() == 2 && dlnaOn && out.last().title == "Away Title");
  const int idleBeforeIdle = idlePics, coversBeforeIdle = out.covers;
  sw.onDlnaState({false, false, "", ""});
  CHECK(out.last().title == "Waiting for cast" && name == "DLNA" && !out.lastPlayback());
  CHECK(idlePics == idleBeforeIdle + 1 && out.covers == coversBeforeIdle);
  sw.onDlnaState({true, false, "", "Someone"});
  CHECK(out.last().title == "DLNA stream" && out.last().artist == "Someone");
  CHECK(otherPics == 0);  // every fallback picture above was the idle one

  std::system(("rm -rf '" + root + "'").c_str());
}

int main(int argc, char** argv) {
  g_assets = argc > 1 ? argv[1] : "tests/assets/music";
  testDecoders();
  testId3();
  const std::string r = makeRadio();
  testLibrary(r);
  testSwitch(r);
  testSpotifyStates(r);
  testDlnaLibrary(r);
  testDlnaShownCollisionDefault();
  testDlnaFolderFull();
  testDlnaSwitch();
  std::system(("rm -rf '" + r.substr(0, r.rfind('/')) + "'").c_str());
  if (g_fail) {
    std::fprintf(stderr, "%d check(s) failed\n", g_fail);
    return 1;
  }
  std::puts("music: all checks passed");
  return 0;
}
