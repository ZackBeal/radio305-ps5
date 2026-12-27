// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 ZackBeal
// Music folders next to Spotify: decoders + tags, the folder list, and the
// Spotify <-> folder switch (controls, labels, audio).
#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <limits>
#include <memory>
#include <mutex>
#include <random>
#include <string>
#include <thread>
#include <unordered_set>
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

// Thousands of songs in one input: the basename dedup keeps the first path seen and is a set
// per folder (one pass), within a folder and across the console and USB roots. No timing
// assertion: the counts and the kept paths are the contract.
static void testLibraryDedup() {
  char tmpl[] = "/tmp/sr_music_dedup_XXXXXX";
  const std::string root = mkdtemp(tmpl);
  const std::string r1 = root + "/ps5", r2 = root + "/usb";
  const std::string merged = r1 + "/Local";  // a subfolder named like the root merges into the same input
  mkdir(r1.c_str(), 0777);
  mkdir(r2.c_str(), 0777);
  mkdir(merged.c_str(), 0777);
  std::vector<std::string> names;
  for (int i = 0; i < 5000; ++i) names.push_back("song" + std::to_string(i) + ".mp3");
  std::mt19937 rng(1234);  // deterministic: same tree on every run
  std::shuffle(names.begin(), names.end(), rng);
  for (const auto& n : names) writeText(r1 + "/" + n, "");
  for (size_t i = 0; i < 500; ++i) writeText(merged + "/" + names[i], "");  // repeats: dropped
  const size_t shared = 300;
  for (size_t i = 0; i < shared; ++i) writeText(r2 + "/" + names[i], "");  // kept once: the PS5 copy
  for (int i = 0; i < 700; ++i) writeText(r2 + "/usb" + std::to_string(i) + ".mp3", "");

  MusicLibrary lib;
  lib.scan(r1, {r2}, "Spotify", {});
  CHECK(lib.folders().size() == 2);
  if (lib.folders().size() == 2) {
    const auto& tracks = lib.folders()[1].tracks;
    CHECK(tracks.size() == 5700);  // 5000 unique + 700 only on USB
    CHECK(std::is_sorted(tracks.begin(), tracks.end()));
    std::unordered_set<std::string> bases;
    for (const auto& t : tracks) bases.insert(t.substr(t.rfind('/') + 1));
    CHECK(bases.size() == tracks.size());  // no basename twice
    for (size_t i = 0; i < shared; ++i) {
      CHECK(std::count(tracks.begin(), tracks.end(), r1 + "/" + names[i]) == 1);
      CHECK(std::count(tracks.begin(), tracks.end(), r2 + "/" + names[i]) == 0);
    }
    for (size_t i = 0; i < 500; i += 50) CHECK(std::count(tracks.begin(), tracks.end(), merged + "/" + names[i]) == 0);
  }
  std::system(("rm -rf '" + root + "'").c_str());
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

  // select folder 2: Spotify pauses, its audio is muted, the folder's first song plays.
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

// The AirPlay folder: appended after the scan, named (or "AirPlay" by default), remembered by
// startFolder like any other input. addAirPlayFolder returns false without mutating folders_
// on a shown-name collision, on a second AirPlay folder, or past kMaxFolders.
static void testAirPlayLibrary(const std::string& r) {
  MusicLibrary lib;
  lib.scan(r, {}, "Spotify", {});
  CHECK(lib.folders().size() == 3);
  if (lib.folders().size() != 3) return;
  // Shown-name collisions are rejected before any AirPlay folder exists (the scanned
  // folders show as "Spotify", "Local" and "Chill|Vibes"); nothing is mutated.
  CHECK(!lib.addAirPlayFolder("Local"));
  CHECK(!lib.addAirPlayFolder("Spotify"));
  CHECK(!lib.addAirPlayFolder("Chill|Vibes"));
  CHECK(lib.folders().size() == 3);
  CHECK(lib.addAirPlayFolder("AirPlay"));
  CHECK(lib.folders().size() == 4 && lib.folders()[3].isAirPlay() && lib.folders()[3].kind == FolderKind::AirPlay);
  CHECK(lib.folders()[3].name == "AirPlay" && lib.folders()[3].shown == "AirPlay" && lib.folders()[3].tracks.empty());
  // A second AirPlay folder is rejected whatever name it is given ("" means "AirPlay").
  CHECK(!lib.addAirPlayFolder("AirPlay"));
  CHECK(!lib.addAirPlayFolder(""));
  CHECK(!lib.addAirPlayFolder());
  CHECK(!lib.addAirPlayFolder("Living Room"));
  CHECK(lib.folders().size() == 4);
  const std::string last = r + "/last-channel-airplay.txt";
  writeText(last, "AirPlay\n");  // restored from the remembered channel, like the others
  CHECK(lib.startFolder(last) == 3);
  writeText(last, "Living Room\n");
  CHECK(lib.startFolder(last) == 0);
  writeText(last, "Gone\n");
  CHECK(lib.startFolder(last) == 0);
  std::remove(last.c_str());
  // The AirPlay duplicate guard is per kind: a DLNA folder can still be appended.
  CHECK(lib.addDlnaFolder("DLNA"));
  CHECK(lib.folders().size() == 5 && lib.folders()[4].isDlna());
}

// The default/empty AirPlay name colliding with a *Files* folder shown as "AirPlay" is a
// shown-name collision (no AirPlay folder exists yet), so it is rejected too; a different
// shown name is still accepted.
static void testAirPlayShownCollisionDefault() {
  char tmpl[] = "/tmp/sr_airplay_shown_XXXXXX";
  const std::string root = mkdtemp(tmpl);
  const std::string r = root + "/radio";
  mkdir(r.c_str(), 0777);
  mkdir((r + "/AirPlay").c_str(), 0777);
  copyFile(g_assets + "/a.mp3", r + "/AirPlay/a.mp3");
  MusicLibrary lib;
  lib.scan(r, {}, "Spotify", {});  // 0 Spotify, 1 a music folder shown as "AirPlay"
  CHECK(lib.folders().size() == 2 && !lib.folders()[1].isAirPlay() && lib.folders()[1].shown == "AirPlay");
  if (lib.folders().size() != 2) {
    std::system(("rm -rf '" + root + "'").c_str());
    return;
  }
  CHECK(!lib.addAirPlayFolder(""));
  CHECK(!lib.addAirPlayFolder("AirPlay"));
  CHECK(!lib.addAirPlayFolder());
  CHECK(lib.folders().size() == 2);
  CHECK(lib.addAirPlayFolder("iPhone"));
  CHECK(lib.folders().size() == 3 && lib.folders()[2].isAirPlay() && lib.folders()[2].shown == "iPhone");
  std::system(("rm -rf '" + root + "'").c_str());
}

// A library already at kMaxFolders (here: Spotify + 15 music folders) rejects the
// AirPlay folder without mutating the list.
static void testAirPlayFolderFull() {
  char tmpl[] = "/tmp/sr_airplay_full_XXXXXX";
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
  CHECK(!lib.addAirPlayFolder("AirPlay"));
  CHECK(!lib.addAirPlayFolder("iPhone"));
  CHECK(lib.folders().size() == MusicLibrary::kMaxFolders);
  for (const auto& f : lib.folders()) CHECK(!f.isAirPlay());
  std::system(("rm -rf '" + root + "'").c_str());
}

// The AirPlay input in the switch: Spotify -> Local -> DLNA -> AirPlay -> Spotify by L2+R2,
// the waiting/connected/playing lines, its cover, "(paused)", no-op skips, and deactivation
// plus flush on the way out. (No FilePlayer thread: folder tracks are announced by hand.)
static void testAirPlaySwitch() {
  char tmpl[] = "/tmp/sr_airplay_XXXXXX";
  const std::string root = mkdtemp(tmpl);
  const std::string r = root + "/radio";
  mkdir(r.c_str(), 0777);
  copyFile(g_assets + "/a.mp3", r + "/a.mp3");  // songs right in radio/: the Local input

  MusicLibrary lib;
  lib.scan(r, {}, "Spotify", {});  // 0 Spotify, 1 Local
  CHECK(lib.addDlnaFolder("DLNA"));  // 2 DLNA
  CHECK(lib.addAirPlayFolder());     // 3 AirPlay, shown by its default name
  CHECK(lib.folders().size() == 4 && lib.folders()[3].isAirPlay() && lib.folders()[3].shown == "AirPlay");
  if (lib.folders().size() != 4) {
    std::system(("rm -rf '" + root + "'").c_str());
    return;
  }

  PcmPipeline pipe(48000, {48000, 2});
  RecMeta out;
  std::atomic<bool> muted{false}, dlnaOn{false}, airPlayOn{false};
  std::atomic<int> airPlayActiveCalls{0};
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
  sw.setDlna(&dl, [&](bool on) { dlnaOn = on; });
  RecSpotify ap;  // the receiver's controls (next, previous, pause)
  sw.setAirPlay(&ap, [&](bool on) { airPlayOn = on; ++airPlayActiveCalls; });  // device name defaults to "AirPlay"
  CHECK(!airPlayOn && airPlayActiveCalls == 1 && !sw.airPlayActive());    // told at once: not the tuned input
  sw.start(0);
  CHECK(sw.folder() == 0 && sw.spotifyActive() && !sw.dlnaActive() && !sw.airPlayActive() && !muted && boost == 6.0f);
  sw.spotifyMeta().onNowPlaying({"Spotify Song", "Spotify Artist", "", "", "spotify:track:1", 0});
  sw.spotifyMeta().onPlaybackState(true);
  CHECK(out.last().title == "Spotify Song" && out.lastPlayback());

  // Spotify -> Local: Spotify pauses, the net is muted, DLNA and AirPlay stay off.
  sw.nextFolder();
  CHECK(sw.folder() == 1 && sp.pauses == 1 && muted && !dlnaOn && !airPlayOn && boost == -2.0f);
  CHECK(lib.startFolder(mem) == 1);

  // Local -> DLNA: the renderer is activated, AirPlay stays off.
  sw.nextFolder();
  CHECK(sw.folder() == 2 && sw.dlnaActive() && dlnaOn && !airPlayOn);
  CHECK(name == "DLNA" && out.last().title == "Waiting for cast");

  // DLNA -> AirPlay: the receiver is activated, the renderer off, "Waiting for AirPlay", no Skip.
  const int idleBeforeAirPlay = idlePics;
  const uint64_t flushBeforeAirPlay = pipe.flushGeneration();
  sw.nextFolder();
  CHECK(sw.folder() == 3 && sw.airPlayActive() && airPlayOn && !dlnaOn && muted && boost == 6.0f);
  CHECK(pipe.flushGeneration() > flushBeforeAirPlay);
  CHECK(name == "AirPlay" && out.last().title == "Waiting for AirPlay");
  CHECK(out.last().artist == "On iPhone/Mac, pick \"AirPlay\"");
  CHECK(!skippable && idlePics == idleBeforeAirPlay + 1 && lastFolderPic == idlePicture());
  CHECK(lib.startFolder(mem) == 3);

  // AirPlay -> Spotify completes the cycle: deactivated, flushed, Spotify resumed and unmuted.
  const uint64_t flushBeforeAway = pipe.flushGeneration();
  const int spPlays = sp.plays;
  sw.nextFolder();
  CHECK(sw.folder() == 0 && !sw.airPlayActive() && !airPlayOn && !muted && boost == 6.0f);
  CHECK(pipe.flushGeneration() > flushBeforeAway && sp.plays == spPlays + 1);
  CHECK(out.last().title == "Spotify Song" && lib.startFolder(mem) == 0);

  // Back on AirPlay: connected but nothing playing shows "Connected"; a cover cast before
  // any playing state, and file tracks, are not shown.
  CHECK(sw.selectFolder(3));
  CHECK(sw.folder() == 3 && airPlayOn && !dlnaOn);
  sw.onAirPlayState({true, false, false, "", "", ""});
  CHECK(out.last().title == "Connected" && out.last().artist == "Play audio on your device");
  CHECK(name == "AirPlay" && !out.lastPlayback() && !skippable);
  const int coversBefore = out.covers;
  const std::vector<uint8_t> castCover{1, 2, 3, 4};
  sw.onAirPlayCover(castCover);
  CHECK(out.covers == coversBefore);
  sw.onFileTrack({"File Song", "File Artist", "", "", "/x/a.mp3", 0});
  CHECK(out.last().title == "Connected");

  // Playing: title, artist and album show, the stored cover goes out; the same state again
  // resends nothing.
  sw.onAirPlayState({true, true, false, "Air Title", "Air Artist", "Air Album"});
  CHECK(out.last().title == "Air Title" && out.last().artist == "Air Artist" && out.last().album == "Air Album");
  CHECK(out.lastPlayback() && !skippable);
  CHECK(name == "AirPlay" && out.covers == coversBefore + 1 && out.coverBytes() == castCover);
  const size_t npBefore = out.npCount();
  sw.onAirPlayState({true, true, false, "Air Title", "Air Artist", "Air Album"});
  CHECK(out.npCount() == npBefore && out.covers == coversBefore + 1);

  // An empty cover while playing brings the fallback picture back; a new one goes straight out.
  const int idleBeforeFallback = idlePics;
  sw.onAirPlayCover({});
  CHECK(idlePics == idleBeforeFallback + 1 && lastFolderPic == idlePicture() && out.covers == coversBefore + 1);
  const StationSwitch::CoverImage castCover2{9, 8, 7};
  sw.onAirPlayCover(castCover2);
  CHECK(out.covers == coversBefore + 2 && out.coverBytes() == castCover2);

  // Next/previous are no-ops on AirPlay: neither Spotify nor the renderer is told.
  const int dlNexts = dl.nexts, dlPrevs = dl.prevs, spNexts = sp.nexts, spPrevs = sp.prevs;
  sw.next();
  sw.previous();
  CHECK(dl.nexts == dlNexts && dl.prevs == dlPrevs && sp.nexts == spNexts && sp.prevs == spPrevs);
  CHECK(out.last().title == "Air Title");

  // Paused, by the sender or by the wheel, names it "(paused)".
  sw.setPaused(true);
  CHECK(name == "AirPlay (paused)");
  sw.setPaused(false);
  CHECK(name == "AirPlay");
  sw.onAirPlayState({true, false, true, "Air Title", "Air Artist", "Air Album"});
  CHECK(name == "AirPlay (paused)" && !out.lastPlayback());
  sw.onAirPlayState({true, true, false, "Air Title", "Air Artist", "Air Album"});
  CHECK(name == "AirPlay" && out.lastPlayback());

  // A state reported while away is cached, not shown; coming back shows it (and its cover).
  sw.onAirPlayState({true, true, false, "", "Someone", ""});
  CHECK(out.last().title == "Streaming" && out.last().artist == "Someone" && out.last().album.empty());
  CHECK(sw.selectFolder(0));
  CHECK(!airPlayOn && out.last().title == "Spotify Song");
  const int coversBeforeAway = out.covers;
  sw.onAirPlayCover({5, 5});
  CHECK(out.covers == coversBeforeAway);
  sw.onAirPlayState({true, true, false, "Away Air", "Away Artist", "Away Album"});
  CHECK(out.last().title == "Spotify Song");
  CHECK(sw.selectFolder(3));
  CHECK(sw.folder() == 3 && airPlayOn && out.last().title == "Away Air" && out.last().artist == "Away Artist");
  CHECK(out.covers == coversBeforeAway + 1 && out.coverBytes() == std::vector<uint8_t>({5, 5}));

  // Going idle (disconnected) clears its cover: the fallback picture returns, no art is sent;
  // a connected-but-idle receiver then shows "Connected" instead.
  const int idleBeforeIdle = idlePics, coversBeforeIdle = out.covers;
  sw.onAirPlayState({false, false, false, "", "", ""});
  CHECK(out.last().title == "Waiting for AirPlay" && name == "AirPlay" && !out.lastPlayback());
  CHECK(idlePics == idleBeforeIdle + 1 && out.covers == coversBeforeIdle);
  sw.onAirPlayState({true, false, false, "", "", ""});
  CHECK(out.last().title == "Connected" && out.last().artist == "Play audio on your device");
  CHECK(otherPics == 0);  // every fallback picture above was the idle one

  std::system(("rm -rf '" + root + "'").c_str());
}

// The AirPlay toggle: disabling AirPlay makes nextFolder and selectFolder skip it; disabling
// it while active switches to the next eligible folder (or silent idle when none is left);
// enabling it from silent idle enters it at once.
static void testAirPlayToggle(const std::string& r) {
  MusicLibrary lib;
  lib.scan(r, {}, "Spotify", {});  // 0 Spotify, 1 Local, 2 Chill
  CHECK(lib.addDlnaFolder("DLNA"));  // 3 DLNA
  CHECK(lib.addAirPlayFolder());     // 4 AirPlay
  CHECK(lib.folders().size() == 5 && lib.folders()[4].isAirPlay());
  PcmPipeline pipe(48000, {48000, 2});
  RecMeta out;
  std::atomic<bool> muted{false}, dlnaOn{false}, airPlayOn{false};
  std::string name;
  bool skippable = true;
  StationSwitch::Display d;
  d.setName = [&](const std::string& n) { name = n; };
  d.setSkippable = [&](bool on) { skippable = on; };
  FilePlayer files(lib, nullptr);
  StationSwitch sw(lib, files, pipe, {&out}, std::move(d), {6.0f, -2.0f}, "");
  RecSpotify sp, dl;
  sw.setSpotify(&sp, &muted);
  sw.setDlna(&dl, [&](bool on) { dlnaOn = on; });
  RecSpotify ap;
  sw.setAirPlay(&ap, [&](bool on) { airPlayOn = on; });
  sw.start(0);
  sw.spotifyMeta().onNowPlaying({"Spotify Song", "Spotify Artist", "", "", "spotify:track:1", 0});
  sw.spotifyMeta().onPlaybackState(true);
  CHECK(sw.folder() == 0 && sw.inputEnabled(FolderKind::AirPlay) && sw.enabledFolderCount() == 5);
  CHECK(!sw.airPlayActive() && !airPlayOn);

  // Disabling AirPlay while Spotify is active leaves the listener where they are.
  sw.setInputEnabled(FolderKind::AirPlay, false);
  CHECK(sw.folder() == 0 && !sw.inputEnabled(FolderKind::AirPlay) && sw.enabledFolderCount() == 4);
  CHECK(!sw.selectFolder(4) && sw.folder() == 0);

  // nextFolder skips the disabled AirPlay on the wrap: Spotify -> Local -> Chill -> DLNA -> Spotify.
  sw.nextFolder();
  CHECK(sw.folder() == 1);
  sw.nextFolder();
  CHECK(sw.folder() == 2);
  sw.nextFolder();
  CHECK(sw.folder() == 3 && sw.dlnaActive() && dlnaOn && !airPlayOn);
  sw.nextFolder();
  CHECK(sw.folder() == 0 && !muted && !dlnaOn);

  // Enabling AirPlay while Spotify is active never yanks the listener off it.
  sw.setInputEnabled(FolderKind::AirPlay, true);
  CHECK(sw.folder() == 0 && sw.enabledFolderCount() == 5 && !airPlayOn);
  CHECK(sw.selectFolder(4));
  CHECK(sw.folder() == 4 && sw.airPlayActive() && airPlayOn && muted);
  CHECK(name == "AirPlay" && out.last().title == "Waiting for AirPlay" && !skippable);

  // Disabling AirPlay while it is active wraps to Spotify, deactivated and unmuted.
  sw.setInputEnabled(FolderKind::AirPlay, false);
  CHECK(sw.folder() == 0 && sw.spotifyActive() && !sw.airPlayActive() && !airPlayOn && !muted);
  CHECK(name == "Spotify");

  // With every other input off too, AirPlay alone can be re-enabled out of silent idle.
  sw.setInputEnabled(FolderKind::Spotify, false);
  CHECK(sw.folder() == 1);
  sw.setInputEnabled(FolderKind::Files, false);
  CHECK(sw.folder() == 3 && sw.dlnaActive());
  sw.setInputEnabled(FolderKind::Dlna, false);
  CHECK(sw.folder() == -1 && name == "Radio 305" && out.last().title == "All inputs off" && !airPlayOn);
  sw.setInputEnabled(FolderKind::AirPlay, true);
  CHECK(sw.folder() == 4 && sw.airPlayActive() && airPlayOn && name == "AirPlay");
  CHECK(out.last().title == "Waiting for AirPlay" && sw.enabledFolderCount() == 1);
  // Disabling the only remaining input is silent idle again.
  sw.setInputEnabled(FolderKind::AirPlay, false);
  CHECK(sw.folder() == -1 && !sw.airPlayActive() && !airPlayOn && muted);
  CHECK(name == "Radio 305" && out.last().title == "All inputs off" && sw.enabledFolderCount() == 0);
}

// Live per-input toggles: disabling the active input (Spotify, then Files, then DLNA)
// switches to the next eligible folder or, with none left, to silent idle (cur_ = -1:
// muted, deactivated, "Radio 305" / "All inputs off", no Skip); enabling a kind while
// idle enters its first eligible folder at once; nextFolder and selectFolder skip
// disabled inputs; enabledFolderCount counts the folders that could be entered. (No
// FilePlayer thread: activate(-1) is what stops it, and the idle transport calls below
// must be harmless no-ops.)
static void testInputEnabled(const std::string& r) {
  MusicLibrary lib;
  lib.scan(r, {}, "Spotify", {});  // 0 Spotify, 1 Local, 2 Chill
  CHECK(lib.addDlnaFolder("DLNA"));  // 3 DLNA
  CHECK(lib.folders().size() == 4);
  PcmPipeline pipe(48000, {48000, 2});
  RecMeta out;
  std::atomic<bool> muted{false}, dlnaOn{false};
  std::string name;
  int idlePics = 0;
  bool skippable = true;
  StationSwitch::Display d;
  d.setName = [&](const std::string& n) { name = n; };
  d.folderPicture = [&](const std::vector<uint8_t>& p) {
    if (p == idlePicture()) ++idlePics;
  };
  d.setSkippable = [&](bool on) { skippable = on; };
  FilePlayer files(lib, nullptr);
  StationSwitch sw(lib, files, pipe, {&out}, std::move(d), {6.0f, -2.0f}, "");
  RecSpotify sp, dl;
  sw.setSpotify(&sp, &muted);
  sw.setDlna(&dl, [&](bool on) { dlnaOn = on; });
  sw.start(0);
  sw.spotifyMeta().onNowPlaying({"Spotify Song", "Spotify Artist", "", "", "spotify:track:1", 0});
  sw.spotifyMeta().onPlaybackState(true);
  CHECK(sw.folder() == 0 && sw.spotifyActive() && !muted);
  CHECK(sw.inputEnabled(FolderKind::Files) && sw.inputEnabled(FolderKind::Spotify) &&
        sw.inputEnabled(FolderKind::Dlna));
  CHECK(sw.enabledFolderCount() == 4);

  // Disabling Spotify while it is active: it pauses and Local takes over.
  const int pausesBefore = sp.pauses;
  sw.setInputEnabled(FolderKind::Spotify, false);
  CHECK(sp.pauses == pausesBefore + 1 && sw.folder() == 1 && !sw.spotifyActive() && muted && name == "Local");
  CHECK(!sw.inputEnabled(FolderKind::Spotify) && sw.enabledFolderCount() == 3);
  CHECK(!sw.selectFolder(0) && sw.folder() == 1);  // a disabled input cannot be selected

  // nextFolder skips the disabled Spotify on the wrap: Local -> Chill -> DLNA -> Local.
  sw.nextFolder();
  CHECK(sw.folder() == 2);
  sw.nextFolder();
  CHECK(sw.folder() == 3 && sw.dlnaActive() && dlnaOn);
  sw.nextFolder();
  CHECK(sw.folder() == 1 && !dlnaOn && muted);

  // Disabling Files while on Local leaves only DLNA; disabling that too is silent idle.
  sw.setInputEnabled(FolderKind::Files, false);
  CHECK(sw.folder() == 3 && sw.dlnaActive() && dlnaOn && sw.enabledFolderCount() == 1);
  const int idleBefore = idlePics;
  sw.setInputEnabled(FolderKind::Dlna, false);
  CHECK(sw.folder() == -1 && sw.activeFolder() == size_t(-1));
  CHECK(!sw.spotifyActive() && !sw.dlnaActive() && muted && !dlnaOn);
  CHECK(name == "Radio 305" && out.last().title == "All inputs off" && !skippable && idlePics == idleBefore + 1);
  CHECK(sw.enabledFolderCount() == 0 && !sw.inputEnabled(FolderKind::Files) &&
        !sw.inputEnabled(FolderKind::Spotify) && !sw.inputEnabled(FolderKind::Dlna));
  // Idle transport and stray callbacks are harmless no-ops (nothing shown, nothing sent).
  const int spNexts = sp.nexts, dlNexts = dl.nexts;
  sw.next();
  sw.previous();
  sw.setPaused(true);
  sw.setPaused(false);
  sw.nextFolder();
  sw.onFileTrack({"Hidden File", "", "", "", "/x/a.mp3", 0});
  sw.spotifyMeta().onNowPlaying({"Cached Song", "Cached Artist", "", "", "spotify:track:2", 0});
  CHECK(sw.folder() == -1 && sp.nexts == spNexts && dl.nexts == dlNexts && out.last().title == "All inputs off");
  CHECK(!sw.selectFolder(0) && !sw.selectFolder(1) && !sw.selectFolder(3) && sw.folder() == -1);

  // Re-enabling Spotify from idle enters it at once (and shows what it cached meanwhile).
  sw.setInputEnabled(FolderKind::Spotify, true);
  CHECK(sw.folder() == 0 && sw.spotifyActive() && !muted && skippable && out.last().title == "Cached Song");
  CHECK(sw.enabledFolderCount() == 1);

  // Back to idle, then re-enabling Files resumes at Local, its first folder.
  sw.setInputEnabled(FolderKind::Spotify, false);
  CHECK(sw.folder() == -1 && sw.enabledFolderCount() == 0);
  sw.setInputEnabled(FolderKind::Files, true);
  CHECK(sw.folder() == 1 && name == "Local" && muted && sw.enabledFolderCount() == 2);

  // Enabling another input while one is active never yanks the listener off it.
  sw.setInputEnabled(FolderKind::Spotify, true);
  CHECK(sw.folder() == 1 && sw.enabledFolderCount() == 3);
  sw.nextFolder();
  CHECK(sw.folder() == 2);
  sw.nextFolder();
  CHECK(sw.folder() == 0 && !muted);  // wraps past the still-disabled DLNA

  // start() on a disabled folder falls back to the first eligible one.
  sw.start(3);
  CHECK(sw.folder() == 0);

  // With everything off, start() stays in silent idle; enabling DLNA alone enters it.
  sw.setInputEnabled(FolderKind::Spotify, false);
  CHECK(sw.folder() == 1);
  sw.setInputEnabled(FolderKind::Files, false);
  CHECK(sw.folder() == -1 && sw.enabledFolderCount() == 0);
  sw.start(0);
  sw.start(1);
  CHECK(sw.folder() == -1 && out.last().title == "All inputs off");
  sw.setInputEnabled(FolderKind::Dlna, true);
  CHECK(sw.folder() == 3 && sw.dlnaActive() && dlnaOn && name == "DLNA" && sw.enabledFolderCount() == 1);
}

// Live setters: setGains clamps, stores both and applies the active input's at once;
// activeFolder tracks selectFolder; selectFolder rejects out-of-bounds and empty Files
// folders (as nextFolder skips them) and accepts the already-active folder.
static void testLiveGainsAndSelect(const std::string& r) {
  MusicLibrary lib;
  lib.scan(r, {}, "Spotify", {});  // 0 Spotify, 1 Local (1 song), 2 Chill (2 songs)
  CHECK(lib.folders().size() == 3);
  if (lib.folders().size() != 3) return;
  // scan() never yields an empty Files folder, so add one synthetically: selectFolder must
  // still refuse it. (lib itself is a non-const local, so this cast only drops the accessor's const.)
  auto& folders = const_cast<std::vector<MusicFolder>&>(lib.folders());
  MusicFolder empty;
  empty.name = empty.shown = "EmptySynthetic";
  empty.kind = FolderKind::Files;
  folders.push_back(empty);
  const size_t emptyIdx = folders.size() - 1;

  PcmPipeline pipe(48000, {48000, 2});
  RecMeta out;
  float boost = 99.0f;
  StationSwitch::Display d;
  d.setBoostDb = [&](float b) { boost = b; };
  FilePlayer files(lib, nullptr);
  StationSwitch sw(lib, files, pipe, {&out}, std::move(d), {6.0f, 0.0f}, "");
  sw.start(0);
  CHECK(boost == 6.0f && sw.activeFolder() == 0 && sw.folder() == 0);
  CHECK(sw.selectFolder(0));             // already active
  CHECK(!sw.selectFolder(emptyIdx));     // empty Files folder: refused, nothing changes
  CHECK(!sw.selectFolder(999));          // out of bounds
  CHECK(sw.activeFolder() == 0);
  sw.setGains(-3.0f, 2.0f);              // on Spotify: its gain applies at once
  CHECK(boost == -3.0f);
  CHECK(sw.selectFolder(1));             // -> music folder: its stored gain applies
  CHECK(sw.activeFolder() == 1 && boost == 2.0f);
  sw.setGains(100.0f, -100.0f);          // clamped to [-24, 18]; music is active: -24 applies
  CHECK(boost == -24.0f);
  sw.setGains(100.0f, 5.0f);             // Spotify's (clamped 18) is stored, not applied here
  CHECK(boost == 5.0f);
  CHECK(sw.selectFolder(0));             // back on Spotify: the clamped gain applies
  CHECK(sw.activeFolder() == 0 && boost == 18.0f);
  CHECK(!sw.selectFolder(emptyIdx) && sw.activeFolder() == 0);

  // NaN gains are no-ops, independently per input: the stored gain is kept
  // (not clamped to a bound), while the other input's new gain still applies.
  const float nan = std::numeric_limits<float>::quiet_NaN();
  sw.setGains(nan, nan);
  CHECK(boost == 18.0f);  // Spotify active: unchanged
  CHECK(sw.selectFolder(1));
  CHECK(boost == 5.0f);  // music: unchanged
  sw.setGains(nan, 7.0f);
  CHECK(boost == 7.0f);
  CHECK(sw.selectFolder(0));
  CHECK(boost == 18.0f);  // Spotify's NaN was ignored
  sw.setGains(3.0f, nan);
  CHECK(boost == 3.0f);
  CHECK(sw.selectFolder(1));
  CHECK(boost == 7.0f);  // music's NaN was ignored

  // folder()/spotifyActive()/dlnaActive() take mx_: they stay consistent and
  // deadlock-free while another thread switches folders.
  {
    std::atomic<bool> stop{false};
    std::atomic<int> bad{0};
    std::thread readers([&] {
      while (!stop) {
        const int f = sw.folder();
        if (f < 0 || size_t(f) >= lib.folders().size()) ++bad;
        (void)sw.spotifyActive();
        (void)sw.dlnaActive();
      }
    });
    for (int i = 0; i < 20; ++i) sw.selectFolder(size_t(i % 2));  // Spotify <-> Local
    stop = true;
    readers.join();
    CHECK(bad == 0);
    CHECK(sw.folder() == int(sw.activeFolder()));
    CHECK(sw.spotifyActive() == (sw.folder() == 0));
    CHECK(!sw.dlnaActive());
  }
}

// Runs f on a helper thread and exits the test binary if it does not finish in time: a
// lock-order deadlock would otherwise hang the whole run instead of failing one check.
static void mustFinishWithin(const char* what, std::function<void()> f, int ms = 3000) {
  auto done = std::make_shared<std::atomic<bool>>(false);
  std::thread t([f, done] {
    f();
    done->store(true);
  });
  const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(ms);
  while (!done->load() && std::chrono::steady_clock::now() < deadline) std::this_thread::sleep_for(5ms);
  if (!done->load()) {
    std::fprintf(stderr, "FAIL: %s did not finish in %d ms (deadlock?)\n", what, ms);
    std::fflush(stderr);
    std::_Exit(1);
  }
  t.join();
}

// A receiver whose controls report their state back synchronously, as the receiver's status
// callback does when it runs from its own setPaused / next / previous.
struct ReentrantAirPlay : Controllable {
  StationSwitch* sw = nullptr;
  std::atomic<int> pauses{0}, plays{0}, skips{0};
  void report(bool paused) {
    StationSwitch::AirPlayInfo info;
    info.connected = true;
    info.playing = true;
    info.paused = paused;
    info.title = "Re Title";
    info.canSkip = true;
    sw->onAirPlayState(info);
  }
  void next() override {
    ++skips;
    report(false);
  }
  void previous() override {
    ++skips;
    report(false);
  }
  void setPaused(bool p) override {
    ++(p ? pauses : plays);
    report(p);
  }
};

// The AirPlay controls: skip and pause reach the sender only while the input is tuned, Skip is
// offered only while the sender can take commands, leaving a playing sender pauses it and coming
// back resumes it (not while the listener has paused, nor after the sender left), unbinding
// stops all of it, and a receiver that re-enters onAirPlayState never deadlocks.
static void testAirPlayControls() {
  char tmpl[] = "/tmp/sr_airplay_ctl_XXXXXX";
  const std::string root = mkdtemp(tmpl);
  const std::string r = root + "/radio";
  mkdir(r.c_str(), 0777);
  copyFile(g_assets + "/a.mp3", r + "/a.mp3");  // songs right in radio/: the Local input

  MusicLibrary lib;
  lib.scan(r, {}, "Spotify", {});  // 0 Spotify, 1 Local
  CHECK(lib.addAirPlayFolder());   // 2 AirPlay
  CHECK(lib.folders().size() == 3 && lib.folders()[2].isAirPlay());
  if (lib.folders().size() != 3) {
    std::system(("rm -rf '" + root + "'").c_str());
    return;
  }

  PcmPipeline pipe(48000, {48000, 2});
  RecMeta out;
  std::atomic<bool> muted{false}, airPlayOn{false};
  bool skippable = false;
  std::string name;
  StationSwitch::Display d;
  d.setName = [&](const std::string& n) { name = n; };
  d.setSkippable = [&](bool on) { skippable = on; };
  FilePlayer files(lib, nullptr);
  StationSwitch sw(lib, files, pipe, {&out}, std::move(d), {6.0f, -2.0f}, "");
  RecSpotify sp, ap;
  sw.setSpotify(&sp, &muted);
  sw.setAirPlay(&ap, [&](bool on) { airPlayOn = on; });
  sw.start(2);
  CHECK(sw.folder() == 2 && airPlayOn && name == "AirPlay");

  // 1. Pause goes to the sender, and only the sender. (Skip forwarding is
  // checked in 2, once the sender reports connected && canSkip.)
  sw.setPaused(true);
  CHECK(ap.pauses == 1 && sp.pauses == 0);
  sw.setPaused(false);
  CHECK(ap.plays == 1 && sp.plays == 0);

  // 2. Skip is offered only while the sender plays and takes remote commands.
  StationSwitch::AirPlayInfo info;
  info.connected = true;
  info.playing = true;
  info.title = "Song";
  info.artist = "Artist";
  info.canSkip = true;
  sw.onAirPlayState(info);
  CHECK(skippable);
  // Skip goes to the sender, and only the sender (now connected && canSkip).
  sw.next();
  sw.previous();
  CHECK(ap.nexts == 1 && ap.prevs == 1 && sp.nexts == 0 && sp.prevs == 0);
  info.canSkip = false;
  sw.onAirPlayState(info);
  CHECK(!skippable);
  info.canSkip = true;
  info.playing = false;
  sw.onAirPlayState(info);
  CHECK(!skippable);
  info.playing = true;
  sw.onAirPlayState(info);
  CHECK(skippable);

  // 3. Leaving a playing sender pauses it; coming back resumes it.
  sw.selectFolder(1);
  CHECK(sw.folder() == 1 && ap.pauses == 2 && !airPlayOn);
  sw.selectFolder(2);
  CHECK(sw.folder() == 2 && ap.plays == 2 && airPlayOn);

  // 4. A wheel pause set while away holds: the sender is not resumed on return.
  sw.selectFolder(1);
  CHECK(ap.pauses == 3);
  sw.setPaused(true);  // on Local: the listener pauses
  sw.selectFolder(2);
  // Entering AirPlay while user-paused now pauses the sender on entry.
  CHECK(sw.folder() == 2 && ap.plays == 2 && ap.pauses == 4 && airPlayOn);
  sw.setPaused(false);  // on AirPlay again: the sender plays
  CHECK(ap.plays == 3);

  // 5. A sender that left while we were away is not resumed when the listener returns.
  sw.selectFolder(1);
  CHECK(ap.pauses == 5);
  info.connected = false;
  info.playing = false;
  info.canSkip = false;
  sw.onAirPlayState(info);
  sw.selectFolder(2);
  CHECK(sw.folder() == 2 && ap.plays == 3 && airPlayOn);

  // 6. Unbinding: nothing reaches the receiver, and a rebind does not resume a stale pause.
  info.connected = true;
  info.playing = true;
  info.canSkip = true;
  sw.onAirPlayState(info);
  sw.selectFolder(1);  // leaves: the sender is paused, resume armed
  CHECK(ap.pauses == 6);
  sw.setAirPlay(nullptr, nullptr);
  sw.setAirPlay(&ap, [&](bool on) { airPlayOn = on; });  // rebound, but not current: Local is
  sw.selectFolder(2);
  CHECK(ap.plays == 3 && airPlayOn);
  sw.setAirPlay(nullptr, nullptr);
  mustFinishWithin("unbound skip and pause", [&] {
    sw.next();
    sw.previous();
    sw.setPaused(true);
    sw.setPaused(false);
  });
  CHECK(ap.nexts == 1 && ap.prevs == 1 && ap.pauses == 6 && ap.plays == 3);

  // 7. A receiver that re-enters onAirPlayState from its own controls: no lock is held there.
  ReentrantAirPlay re;
  re.sw = &sw;
  sw.setAirPlay(&re, nullptr);  // still on AirPlay
  mustFinishWithin("re-entrant pause", [&] { sw.setPaused(true); });
  CHECK(re.pauses == 1 && name == "AirPlay (paused)");
  mustFinishWithin("re-entrant resume", [&] { sw.setPaused(false); });
  CHECK(re.plays == 1 && name == "AirPlay");
  mustFinishWithin("re-entrant skip", [&] {
    sw.next();
    sw.previous();
  });
  CHECK(re.skips == 2 && name == "AirPlay");
  mustFinishWithin("re-entrant leave", [&] { sw.selectFolder(1); });  // pauses the receiver
  CHECK(re.pauses == 2 && sw.folder() == 1);
  mustFinishWithin("re-entrant return", [&] { sw.selectFolder(2); });  // resumes it
  CHECK(re.plays == 2 && sw.folder() == 2 && name == "AirPlay");
  sw.setAirPlay(nullptr, nullptr);

  std::system(("rm -rf '" + root + "'").c_str());
}

// Disabling the AirPlay input while its sender plays sends the sender nothing: no pause, and no
// resume either. A normal switch away still pauses it and coming back resumes it (the control
// that shows this test can see a pause at all). With every other input off, disabling AirPlay
// leaves silent idle, still without a pause.
static void testAirPlayDisableKeepsSender() {
  char tmpl[] = "/tmp/sr_airplay_dis_XXXXXX";
  const std::string root = mkdtemp(tmpl);
  const std::string r = root + "/radio";
  mkdir(r.c_str(), 0777);
  copyFile(g_assets + "/a.mp3", r + "/a.mp3");  // songs right in radio/: the Local input

  MusicLibrary lib;
  lib.scan(r, {}, "Spotify", {});  // 0 Spotify, 1 Local
  CHECK(lib.addAirPlayFolder());   // 2 AirPlay
  if (lib.folders().size() != 3) {
    std::system(("rm -rf '" + root + "'").c_str());
    return;
  }

  PcmPipeline pipe(48000, {48000, 2});
  RecMeta out;
  std::atomic<bool> muted{false}, airPlayOn{false};
  std::string name;
  StationSwitch::Display d;
  d.setName = [&](const std::string& n) { name = n; };
  FilePlayer files(lib, nullptr);
  StationSwitch sw(lib, files, pipe, {&out}, std::move(d), {6.0f, -2.0f}, "");
  RecSpotify sp, ap;
  sw.setSpotify(&sp, &muted);
  sw.setAirPlay(&ap, [&](bool on) { airPlayOn = on; });
  sw.start(2);
  CHECK(sw.folder() == 2 && airPlayOn);

  // A connected sender that is playing and takes remote commands.
  StationSwitch::AirPlayInfo info;
  info.connected = true;
  info.playing = true;
  info.title = "Song";
  info.canSkip = true;
  sw.onAirPlayState(info);

  // Control: a normal switch away pauses the playing sender; coming back resumes it.
  sw.selectFolder(1);
  CHECK(sw.folder() == 1 && ap.pauses == 1);
  sw.selectFolder(2);
  CHECK(sw.folder() == 2 && ap.plays == 1);

  // Disabling AirPlay while it plays: the sender gets no pause (and no resume).
  sw.setInputEnabled(FolderKind::AirPlay, false);
  CHECK(ap.pauses == 1 && ap.plays == 1);
  CHECK(sw.folder() == 0 && !airPlayOn && !sw.inputEnabled(FolderKind::AirPlay));
  CHECK(name == "Spotify" && !muted);

  // Re-enable and enter AirPlay again, then turn off the other inputs: disabling AirPlay as the
  // last live input drops to silent idle, and still sends the sender nothing.
  sw.setInputEnabled(FolderKind::AirPlay, true);
  CHECK(sw.folder() == 0);  // enabling another input never yanks the listener off Spotify
  sw.selectFolder(2);
  CHECK(sw.folder() == 2 && airPlayOn && ap.pauses == 1 && ap.plays == 1);
  sw.setInputEnabled(FolderKind::Spotify, false);
  sw.setInputEnabled(FolderKind::Files, false);
  CHECK(sw.folder() == 2);  // off-kind disables never yank the listener off AirPlay
  sw.setInputEnabled(FolderKind::AirPlay, false);
  CHECK(sw.folder() == -1 && !airPlayOn && muted);
  CHECK(ap.pauses == 1 && ap.plays == 1);

  std::system(("rm -rf '" + root + "'").c_str());
}

// next() and previous() reach the sender only while it is connected and takes remote commands
// (DACP). A sender that cannot answer gets nothing, and Spotify and the files are never told.
static void testAirPlaySkipGate() {
  char tmpl[] = "/tmp/sr_airplay_skip_XXXXXX";
  const std::string root = mkdtemp(tmpl);
  const std::string r = root + "/radio";
  mkdir(r.c_str(), 0777);
  copyFile(g_assets + "/a.mp3", r + "/a.mp3");

  MusicLibrary lib;
  lib.scan(r, {}, "Spotify", {});  // 0 Spotify, 1 Local
  CHECK(lib.addAirPlayFolder());   // 2 AirPlay
  if (lib.folders().size() != 3) {
    std::system(("rm -rf '" + root + "'").c_str());
    return;
  }

  PcmPipeline pipe(48000, {48000, 2});
  RecMeta out;
  std::atomic<bool> muted{false};
  StationSwitch::Display d;
  FilePlayer files(lib, nullptr);
  StationSwitch sw(lib, files, pipe, {&out}, std::move(d), {6.0f, -2.0f}, "");
  RecSpotify sp, ap;
  sw.setSpotify(&sp, &muted);
  sw.setAirPlay(&ap, [](bool) {});
  sw.start(2);
  CHECK(sw.folder() == 2);

  // Connected and playing, but no remote control link: nothing is sent.
  StationSwitch::AirPlayInfo info;
  info.connected = true;
  info.playing = true;
  info.title = "Song";
  info.canSkip = false;
  sw.onAirPlayState(info);
  sw.next();
  sw.previous();
  CHECK(ap.nexts == 0 && ap.prevs == 0);

  // The remote control link without a connection: still nothing is sent.
  info.connected = false;
  info.canSkip = true;
  sw.onAirPlayState(info);
  sw.next();
  sw.previous();
  CHECK(ap.nexts == 0 && ap.prevs == 0);

  // Connected with the remote control link up: both go to the sender, never to Spotify.
  info.connected = true;
  info.canSkip = true;
  sw.onAirPlayState(info);
  sw.next();
  sw.previous();
  CHECK(ap.nexts == 1 && ap.prevs == 1);
  CHECK(sp.nexts == 0 && sp.prevs == 0);

  std::system(("rm -rf '" + root + "'").c_str());
}

// The wheel's pause is carried into AirPlay: entering it while paused holds the sender paused,
// and a sender that reconnects while paused shows "(paused)" with no playback (never a plain
// label). Unpausing resumes it. A pause left on the receiver from an earlier session is cleared
// when the listener enters without pausing.
static void testAirPlayPauseCarry() {
  char tmpl[] = "/tmp/sr_airplay_pause_XXXXXX";
  const std::string root = mkdtemp(tmpl);
  const std::string r = root + "/radio";
  mkdir(r.c_str(), 0777);
  copyFile(g_assets + "/a.mp3", r + "/a.mp3");

  MusicLibrary lib;
  lib.scan(r, {}, "Spotify", {});  // 0 Spotify, 1 Local
  CHECK(lib.addAirPlayFolder());   // 2 AirPlay
  if (lib.folders().size() != 3) {
    std::system(("rm -rf '" + root + "'").c_str());
    return;
  }

  PcmPipeline pipe(48000, {48000, 2});
  RecMeta out;
  std::atomic<bool> muted{false}, airPlayOn{false};
  std::string name;
  StationSwitch::Display d;
  d.setName = [&](const std::string& n) { name = n; };
  FilePlayer files(lib, nullptr);
  StationSwitch sw(lib, files, pipe, {&out}, std::move(d), {6.0f, -2.0f}, "");
  RecSpotify sp, ap;
  sw.setSpotify(&sp, &muted);
  sw.setAirPlay(&ap, [&](bool on) { airPlayOn = on; });
  sw.start(0);
  sw.setPaused(true);  // on Spotify: the listener pauses
  CHECK(sp.pauses == 1);

  // Entering AirPlay while the wheel is paused: the sender is paused too.
  sw.selectFolder(2);
  CHECK(sw.folder() == 2 && airPlayOn && ap.pauses == 1 && ap.plays == 0);

  // A new sender connects while the pause holds: the receiver reports paused (its pause
  // outlives the session), then the new sender's RECORD: playing, still paused.
  StationSwitch::AirPlayInfo info;
  info.connected = true;
  info.paused = true;
  sw.onAirPlayState(info);
  CHECK(name == "AirPlay (paused)");
  info.playing = true;
  info.title = "New Sender";
  sw.onAirPlayState(info);
  CHECK(name == "AirPlay (paused)" && !out.lastPlayback() && out.last().title == "New Sender");

  // Unpausing resumes the sender; its report then clears the label and plays.
  sw.setPaused(false);
  CHECK(ap.plays == 1);
  info.paused = false;
  sw.onAirPlayState(info);
  CHECK(name == "AirPlay" && out.lastPlayback());

  // A pause left on the receiver while the listener is elsewhere, with the wheel not paused:
  // entering AirPlay clears it, so the fresh session never mutes under the plain label.
  sw.selectFolder(0);
  CHECK(sw.folder() == 0);
  info.paused = true;  // left over: reported while we are away
  sw.onAirPlayState(info);
  const int playsBefore = ap.plays;
  sw.selectFolder(2);
  CHECK(sw.folder() == 2 && ap.plays == playsBefore + 1);

  std::system(("rm -rf '" + root + "'").c_str());
}

// The AirPlay make-up gain: entering AirPlay applies its own gain (not Spotify's, not the music's,
// and DLNA keeps the music gain); the live setGains third argument changes it while AirPlay plays,
// clamped to [-24, 18], and it is kept for the next entry. The Spotify and Local gains do not move
// with it, and a two-argument setGains leaves the AirPlay gain alone.
static void testAirPlayGain(const std::string& r) {
  MusicLibrary lib;
  lib.scan(r, {}, "Spotify", {});  // 0 Spotify, 1 Local
  CHECK(lib.addDlnaFolder("DLNA"));  // 2 DLNA
  CHECK(lib.addAirPlayFolder());     // 3 AirPlay
  if (lib.folders().size() != 4) return;
  PcmPipeline pipe(48000, {48000, 2});
  RecMeta out;
  std::atomic<bool> muted{false}, airPlayOn{false};
  float boost = 99.0f;
  StationSwitch::Display d;
  d.setBoostDb = [&](float b) { boost = b; };
  FilePlayer files(lib, nullptr);
  StationSwitch sw(lib, files, pipe, {&out}, std::move(d), {6.0f, -2.0f, 4.0f}, "");
  const float nan = std::numeric_limits<float>::quiet_NaN();
  RecSpotify sp, dl, ap;
  sw.setSpotify(&sp, &muted);
  sw.setDlna(&dl, [](bool) {});
  sw.setAirPlay(&ap, [&](bool on) { airPlayOn = on; });
  sw.start(0);
  CHECK(sw.folder() == 0 && boost == 6.0f);

  // Each kind applies its own gain when entered: AirPlay 4, Local -2, DLNA (music) -2.
  CHECK(sw.selectFolder(3) && airPlayOn && boost == 4.0f);
  CHECK(sw.selectFolder(1) && !airPlayOn && boost == -2.0f);
  CHECK(sw.selectFolder(2) && boost == -2.0f);

  // Changed while Local plays: stored, not applied here. Spotify and Local keep their gains.
  sw.setGains(nan, nan, 9.0f);
  CHECK(boost == -2.0f);
  CHECK(sw.selectFolder(3) && boost == 9.0f);
  CHECK(sw.selectFolder(0) && boost == 6.0f);  // Spotify unchanged
  CHECK(sw.selectFolder(1) && boost == -2.0f);  // Local unchanged

  // Changed live while AirPlay plays: applied at once, clamped to [-24, 18].
  CHECK(sw.selectFolder(3) && boost == 9.0f);
  sw.setGains(nan, nan, 11.0f);
  CHECK(boost == 11.0f);
  sw.setGains(nan, nan, 100.0f);
  CHECK(boost == 18.0f);
  sw.setGains(nan, nan, -100.0f);
  CHECK(boost == -24.0f);

  // A Spotify change while AirPlay plays: stored for Spotify only, AirPlay's -24 still applies.
  sw.setGains(7.0f, nan, nan);
  CHECK(boost == -24.0f);
  CHECK(sw.selectFolder(0) && boost == 7.0f);  // Spotify's new gain
  CHECK(sw.selectFolder(3) && boost == -24.0f);  // AirPlay's gain kept across the entry

  // A two-argument call leaves the AirPlay gain alone: a Local change is applied on Local only.
  sw.setGains(nan, 3.0f);
  CHECK(sw.selectFolder(1) && boost == 3.0f);
  CHECK(sw.selectFolder(3) && boost == -24.0f);

  // Leaving AirPlay and wrapping around: the Spotify gain (7) is what Spotify plays with.
  sw.setGains(nan, nan, 5.0f);
  CHECK(sw.selectFolder(0) && boost == 7.0f);
  CHECK(sw.selectFolder(3) && boost == 5.0f);
  sw.nextFolder();
  CHECK(sw.folder() == 0 && boost == 7.0f);
}

// ---- Triangle play/pause (StationSwitch::togglePaused): each input holds its own pause ----

// Triangle on the Local (Files) input: its audio is held and the wheel says Play; the wheel's own
// resume does not release the hold; L2+R2 away and back keeps it held and shows the Local song
// again; L2+R2 to Spotify resumes Spotify, which only the leave had paused.
static void testLocalPause(const std::string& r) {
  MusicLibrary lib;
  lib.scan(r, {}, "Spotify", {});  // 0 Spotify, 1 Local (a.mp3), 2 Chill (b.flac, c.ogg)
  CHECK(lib.folders().size() == 3);
  if (lib.folders().size() != 3) return;
  PcmPipeline pipe(48000, {48000, 2});
  RecMeta out;
  std::atomic<bool> running{true}, muted{false};
  StationSwitch* swp = nullptr;
  FilePlayer files(lib, [&](const NowPlaying& np) {
    if (swp) swp->onFileTrack(np);
  });
  std::string name;
  PauseAction pa = PauseAction::None;
  bool skippable = false;
  StationSwitch::Display d;
  d.setName = [&](const std::string& n) { name = n; };
  d.setControlsFn = [&](bool s, PauseAction p) {
    skippable = s;
    pa = p;
  };
  RecSpotify sp;
  StationSwitch sw(lib, files, pipe, {&out}, std::move(d), {}, "");
  swp = &sw;
  sw.setSpotify(&sp, &muted);
  sw.spotifyMeta().onNowPlaying({"Spotify Song", "Spotify Artist", "", "", "spotify:track:1", 0});
  sw.spotifyMeta().onPlaybackState(true);
  sw.start(0);
  std::thread ft([&] { files.run(pipe, running); });

  sw.nextFolder();  // -> Local: Spotify pauses for it
  CHECK(sw.folder() == 1 && sp.pauses == 1 && muted);
  CHECK(waitFor([&] { return out.last().title == "Sine Song"; }));
  CHECK(name == "Local" && skippable && pa == PauseAction::Pause);

  sw.togglePaused();  // Triangle: the Local input is held, Spotify is not touched
  CHECK(name == "Local (paused)" && skippable && pa == PauseAction::Play);
  CHECK(sp.pauses == 1 && sp.plays == 0);

  // The wheel's resume does not release the Triangle hold of this input.
  sw.setPaused(false);
  CHECK(name == "Local (paused)" && pa == PauseAction::Play);

  // L2+R2 away: the Files input stays held in the next folder; Spotify is not paused again.
  sw.nextFolder();  // -> Chill
  CHECK(sw.folder() == 2 && name == "Chill|Vibes (paused)" && sp.pauses == 1);
  CHECK(waitFor([&] { return out.last().title == "Flac Title"; }));

  // L2+R2 to Spotify resumes it: the pause was the leave's, not the listener's on Spotify.
  sw.nextFolder();  // -> Spotify (wraps)
  CHECK(sw.folder() == 0 && sp.plays == 1 && !muted && out.last().title == "Spotify Song");

  // Back on Local: still held, and its own song shows, not the Spotify one.
  sw.selectFolder(1);
  CHECK(sw.folder() == 1 && name == "Local (paused)");
  CHECK(waitFor([&] { return out.last().title == "Sine Song"; }));
  CHECK(out.last().title != "Spotify Song" && pa == PauseAction::Play);

  sw.togglePaused();  // Triangle again: the Local input plays
  CHECK(name == "Local" && pa == PauseAction::Pause && skippable);
  CHECK(sp.plays == 1);

  running = false;
  ft.join();
}

// Next and Prev while the Local input is held: the wheel moves to the other song and nothing is
// played (the pipeline gets no audio); resuming plays the song that is shown.
static void testLocalPauseSkip(const std::string& r) {
  MusicLibrary lib;
  lib.scan(r, {}, "Spotify", {});  // 0 Spotify, 1 Local, 2 Chill (b.flac "Flac Title", c.ogg "Ogg Title")
  CHECK(lib.folders().size() == 3);
  if (lib.folders().size() != 3) return;
  PcmPipeline pipe(48000, {48000, 2});
  RecMeta out;
  std::atomic<bool> running{true};
  StationSwitch* swp = nullptr;
  FilePlayer files(lib, [&](const NowPlaying& np) {
    if (swp) swp->onFileTrack(np);
  });
  std::string name;
  PauseAction pa = PauseAction::None;
  bool skippable = false;
  StationSwitch::Display d;
  d.setName = [&](const std::string& n) { name = n; };
  d.setControlsFn = [&](bool s, PauseAction p) {
    skippable = s;
    pa = p;
  };
  StationSwitch sw(lib, files, pipe, {&out}, std::move(d), {}, "");
  swp = &sw;
  sw.start(2);  // Chill
  std::thread ft([&] { files.run(pipe, running); });
  std::atomic<uint64_t> pulled{0};
  std::thread consumer([&] {  // the game pulling audio
    std::vector<int16_t> buf(960 * 2);
    while (running) {
      pulled += pipe.pullAvailable(buf.data(), 960);
      std::this_thread::sleep_for(5ms);
    }
  });
  CHECK(waitFor([&] { return out.last().title == "Flac Title"; }));
  CHECK(waitFor([&] { return pulled > 9600; }));  // it plays

  sw.togglePaused();
  CHECK(name == "Chill|Vibes (paused)" && pa == PauseAction::Play && skippable);
  std::this_thread::sleep_for(1500ms);  // what was buffered drains
  const uint64_t held = pulled;
  std::this_thread::sleep_for(400ms);
  CHECK(pulled == held);  // no audio while held

  // Next while held: the next song shows, still held, and still no audio.
  sw.next();
  CHECK(waitFor([&] { return out.last().title == "Ogg Title"; }));
  CHECK(name == "Chill|Vibes (paused)" && pa == PauseAction::Play);
  std::this_thread::sleep_for(1500ms);
  const uint64_t held2 = pulled;
  std::this_thread::sleep_for(400ms);
  CHECK(pulled == held2);

  // Prev while held: back to the first song, still held.
  sw.previous();
  CHECK(waitFor([&] { return out.last().title == "Flac Title"; }));
  CHECK(name == "Chill|Vibes (paused)" && pa == PauseAction::Play);

  // Resume: the song on the wheel plays.
  const uint64_t held3 = pulled;
  sw.togglePaused();
  CHECK(name == "Chill|Vibes" && pa == PauseAction::Pause);
  CHECK(waitFor([&] { return pulled > held3 + 9600; }));

  running = false;
  ft.join();
  consumer.join();
}

// Triangle on Spotify: a tap asks Soloist for the opposite state at once and the wheel shows it;
// Soloist's echo settles it, and an intent without an echo runs out after kSpotifyPendingMs.
// A confirmed pause flushes. Triangle with Spotify pausing and leaving at once does not arm the resume.
// Spotify offline, stalled or with nothing loaded: Triangle does nothing.
static void testSpotifyPauseToggle(const std::string& r) {
  MusicLibrary lib;
  lib.scan(r, {}, "Spotify", {});  // 0 Spotify, 1 Local, 2 Chill
  PcmPipeline pipe(48000, {48000, 2});
  RecMeta out;
  std::atomic<bool> muted{false};
  std::atomic<int64_t> fakeNow{1000};
  std::string name;
  PauseAction pa = PauseAction::None;
  bool skippable = false;
  StationSwitch::Display d;
  d.setName = [&](const std::string& n) { name = n; };
  d.setControlsFn = [&](bool s, PauseAction p) {
    skippable = s;
    pa = p;
  };
  FilePlayer files(lib, nullptr);
  RecSpotify sp;
  StationSwitch sw(lib, files, pipe, {&out}, std::move(d), {}, "");
  sw.setSpotify(&sp, &muted);
  sw.setClockForTest([&] { return fakeNow.load(); });
  sw.start(0);
  MetadataSink& m = sw.spotifyMeta();
  m.onLink(SourceLink::Ready);
  m.onNowPlaying({"Song", "Artist", "", "", "spotify:track:1", 0});
  m.onPlaybackState(true);
  CHECK(name == "Spotify" && skippable && pa == PauseAction::Pause);

  // Rapid double tap before the echo: pause, then play, each shown at once.
  sw.togglePaused();
  CHECK(sp.pauses == 1 && name == "Spotify (paused)" && pa == PauseAction::Play);
  sw.togglePaused();
  CHECK(sp.plays == 1 && name == "Spotify" && pa == PauseAction::Pause);
  m.onPlaybackState(true);  // Soloist confirms the last intent
  CHECK(name == "Spotify" && sp.pauses == 1 && sp.plays == 1);

  // An intent with no echo runs out after kSpotifyPendingMs (3000 ms).
  fakeNow = 5000;
  sw.togglePaused();  // pause, pending from 5000
  CHECK(sp.pauses == 2 && name == "Spotify (paused)");
  fakeNow = 5000 + 2999;
  m.onNowPlaying({"Song", "Artist", "", "", "spotify:track:1", 0});  // still pending
  CHECK(name == "Spotify (paused)");
  fakeNow = 5000 + 3000;
  m.onNowPlaying({"Song", "Artist", "", "", "spotify:track:1", 0});  // expired: Soloist's state (playing)
  CHECK(name == "Spotify" && pa == PauseAction::Pause);

  // A confirmed pause echo settles the intent and flushes what is left of Spotify's audio.
  fakeNow = 9000;
  sw.togglePaused();
  CHECK(sp.pauses == 3);
  const uint64_t flushBefore = pipe.flushGeneration();
  m.onPlaybackState(false);
  CHECK(pipe.flushGeneration() > flushBefore && name == "Spotify (paused)" && pa == PauseAction::Play);
  sw.togglePaused();  // held by the echo: play
  CHECK(sp.plays == 2 && name == "Spotify" && pa == PauseAction::Pause);
  m.onPlaybackState(true);
  CHECK(name == "Spotify");

  // Triangle pause, then L2+R2 before the echo: the resume is not armed (no second pause, no resume).
  sw.togglePaused();
  const int pausesNow = sp.pauses;
  sw.nextFolder();  // -> Local
  CHECK(sw.folder() == 1 && sp.pauses == pausesNow);
  sw.nextFolder();  // -> Chill
  sw.nextFolder();  // -> Spotify (wraps)
  CHECK(sw.folder() == 0 && sp.plays == 2);

  // Offline, stalled, or nothing loaded: Triangle does nothing and offers no hint.
  const int pauses0 = sp.pauses, plays0 = sp.plays;
  m.onLink(SourceLink::Offline);
  sw.togglePaused();
  CHECK(name == "Spotify" && pa == PauseAction::None && !skippable);
  m.onLink(SourceLink::Stalled);
  sw.togglePaused();
  m.onLink(SourceLink::Ready);
  m.onNowPlaying(NowPlaying{});
  sw.togglePaused();
  CHECK(sp.pauses == pauses0 && sp.plays == plays0);
  CHECK(name == "Spotify" && pa == PauseAction::None && !skippable);
}

// Triangle on AirPlay (over DACP): pauses and resumes the sender, flushes on the pause, resumes a
// sender the phone paused, and does nothing without remote commands or while disconnected. A
// disconnect keeps the listener's hold: the next sender comes back held, and Triangle releases it.
static void testAirPlayTogglePause(const std::string& r) {
  MusicLibrary lib;
  lib.scan(r, {}, "Spotify", {});  // 0 Spotify, 1 Local
  CHECK(lib.addAirPlayFolder());   // 2 AirPlay
  if (lib.folders().size() != 3) return;
  PcmPipeline pipe(48000, {48000, 2});
  RecMeta out;
  std::atomic<bool> muted{false}, airPlayOn{false};
  std::string name;
  PauseAction pa = PauseAction::None;
  bool skippable = false;
  StationSwitch::Display d;
  d.setName = [&](const std::string& n) { name = n; };
  d.setControlsFn = [&](bool s, PauseAction p) {
    skippable = s;
    pa = p;
  };
  FilePlayer files(lib, nullptr);
  RecSpotify sp, ap;
  StationSwitch sw(lib, files, pipe, {&out}, std::move(d), {}, "");
  sw.setSpotify(&sp, &muted);
  sw.setAirPlay(&ap, [&](bool on) { airPlayOn = on; });
  sw.start(2);
  CHECK(sw.folder() == 2 && airPlayOn);

  StationSwitch::AirPlayInfo info;
  info.connected = true;
  info.playing = true;
  info.title = "Song";
  info.canSkip = true;
  sw.onAirPlayState(info);
  CHECK(name == "AirPlay" && pa == PauseAction::Pause);

  // Pause: the sender is paused, the wheel says Play, and the pipeline flushes.
  const uint64_t flushBefore = pipe.flushGeneration();
  sw.togglePaused();
  CHECK(ap.pauses == 1 && sp.pauses == 0);
  CHECK(name == "AirPlay (paused)" && pa == PauseAction::Play);
  CHECK(pipe.flushGeneration() > flushBefore);

  // Play: the sender resumes, and nothing is flushed.
  const uint64_t flushPaused = pipe.flushGeneration();
  sw.togglePaused();
  CHECK(ap.plays == 1 && name == "AirPlay" && pa == PauseAction::Pause);
  CHECK(pipe.flushGeneration() == flushPaused);

  // The sender echoes a pause: Triangle resumes it.
  sw.togglePaused();
  CHECK(ap.pauses == 2);
  info.paused = true;
  sw.onAirPlayState(info);
  CHECK(name == "AirPlay (paused)");
  sw.togglePaused();
  CHECK(ap.plays == 2);
  info.paused = false;  // the sender's echo of the resume
  sw.onAirPlayState(info);
  CHECK(name == "AirPlay" && pa == PauseAction::Pause);

  // The phone stopped the sender (not playing): Triangle resumes it.
  info.paused = false;
  info.playing = false;
  sw.onAirPlayState(info);
  sw.togglePaused();
  CHECK(ap.plays == 3);

  // No remote commands, or disconnected: Triangle sends nothing.
  info.playing = true;
  info.canSkip = false;
  sw.onAirPlayState(info);
  const int pauses0 = ap.pauses, plays0 = ap.plays;
  sw.togglePaused();
  CHECK(ap.pauses == pauses0 && ap.plays == plays0);
  info.canSkip = true;
  info.connected = false;
  sw.onAirPlayState(info);
  sw.togglePaused();
  CHECK(ap.pauses == pauses0 && ap.plays == plays0);

  // The listener's hold outlives the sender: a disconnect shows "Waiting for AirPlay" with no hint,
  // and the next sender comes back held (Play), so Triangle releases it.
  info.connected = true;
  info.playing = true;
  info.paused = false;
  sw.onAirPlayState(info);
  sw.togglePaused();
  CHECK(ap.pauses == pauses0 + 1 && name == "AirPlay (paused)");
  info.connected = false;
  info.playing = false;
  sw.onAirPlayState(info);
  CHECK(name == "AirPlay" && pa == PauseAction::None);
  info.connected = true;
  info.playing = true;
  info.canSkip = true;
  sw.onAirPlayState(info);
  CHECK(name == "AirPlay (paused)" && pa == PauseAction::Play);
  sw.togglePaused();
  CHECK(ap.plays == plays0 + 1 && name == "AirPlay" && pa == PauseAction::Pause);
}

// Triangle on DLNA: holds the renderer while the cast plays (Play on the wheel) and flushes on the hold.
// A pause the caster made is not the listener's: no hint, and Triangle leaves it. A finished cast drops
// the hold, so the next cast starts playing.
static void testDlnaTogglePause(const std::string& r) {
  MusicLibrary lib;
  lib.scan(r, {}, "Spotify", {});  // 0 Spotify, 1 Local, 2 Chill
  CHECK(lib.addDlnaFolder("DLNA"));  // 3 DLNA
  if (lib.folders().size() != 4) return;
  PcmPipeline pipe(48000, {48000, 2});
  RecMeta out;
  std::atomic<bool> muted{false}, dlnaOn{false};
  std::string name;
  PauseAction pa = PauseAction::None;
  bool skippable = true;
  StationSwitch::Display d;
  d.setName = [&](const std::string& n) { name = n; };
  d.setControlsFn = [&](bool s, PauseAction p) {
    skippable = s;
    pa = p;
  };
  FilePlayer files(lib, nullptr);
  RecSpotify sp, dl;
  StationSwitch sw(lib, files, pipe, {&out}, std::move(d), {}, "");
  sw.setSpotify(&sp, &muted);
  sw.setDlna(&dl, [&](bool on) { dlnaOn = on; });
  sw.start(3);
  CHECK(sw.folder() == 3 && dlnaOn && !skippable && pa == PauseAction::None);
  const int playsStart = dl.plays;  // entering applies the (unpaused) wheel state: one play

  sw.onDlnaState({true, false, "Cast", "Artist"});
  CHECK(name == "DLNA" && pa == PauseAction::Pause);

  // Hold: the renderer is paused, the wheel says Play, and the pipeline flushes.
  const uint64_t flushBefore = pipe.flushGeneration();
  sw.togglePaused();
  CHECK(dl.pauses == 1 && name == "DLNA (paused)" && pa == PauseAction::Play);
  CHECK(pipe.flushGeneration() > flushBefore);

  // Play: the renderer resumes.
  sw.togglePaused();
  CHECK(dl.plays == playsStart + 1 && name == "DLNA" && pa == PauseAction::Pause);

  // The caster paused the cast itself: no hint, and Triangle does nothing.
  sw.onDlnaState({false, true, "Cast", "Artist"});
  CHECK(name == "DLNA (paused)" && pa == PauseAction::None);
  const int pauses0 = dl.pauses, plays0 = dl.plays;
  sw.togglePaused();
  CHECK(dl.pauses == pauses0 && dl.plays == plays0);

  // Playing again: Triangle holds it; the cast ends: the hold is dropped and the renderer resumed.
  sw.onDlnaState({true, false, "Cast", "Artist"});
  sw.togglePaused();
  CHECK(dl.pauses == pauses0 + 1 && pa == PauseAction::Play);
  const int plays1 = dl.plays;
  sw.onDlnaState({false, false, "", ""});
  CHECK(dl.plays == plays1 + 1);

  // The next cast starts unheld: Triangle pauses it (not resumes).
  sw.onDlnaState({true, false, "Next", "Artist"});
  CHECK(name == "DLNA" && pa == PauseAction::Pause);
  sw.togglePaused();
  CHECK(dl.pauses == pauses0 + 2);
}

// With every input off, Triangle is a no-op: nothing is paused or played, and the wheel shows no hint.
static void testTogglePausedSilentIdle(const std::string& r) {
  MusicLibrary lib;
  lib.scan(r, {}, "Spotify", {});  // 0 Spotify, 1 Local, 2 Chill
  PcmPipeline pipe(48000, {48000, 2});
  RecMeta out;
  std::atomic<bool> muted{false};
  std::string name;
  PauseAction pa = PauseAction::Pause;
  bool skippable = true;
  StationSwitch::Display d;
  d.setName = [&](const std::string& n) { name = n; };
  d.setControlsFn = [&](bool s, PauseAction p) {
    skippable = s;
    pa = p;
  };
  FilePlayer files(lib, nullptr);
  RecSpotify sp;
  StationSwitch sw(lib, files, pipe, {&out}, std::move(d), {}, "");
  sw.setSpotify(&sp, &muted);
  sw.start(0);  // Spotify, with nothing playing
  sw.setInputEnabled(FolderKind::Spotify, false);  // -> Local
  sw.setInputEnabled(FolderKind::Files, false);    // -> silent idle
  CHECK(sw.folder() == -1 && name == "Radio 305" && !skippable && pa == PauseAction::None);
  const int pauses = sp.pauses, plays = sp.plays;
  sw.togglePaused();
  CHECK(sw.folder() == -1 && sp.pauses == pauses && sp.plays == plays);
  CHECK(name == "Radio 305" && !skippable && pa == PauseAction::None);
}

// ---- Post-review polish (Slice A): per-input holds, pending expiry, stale folders, display ----

// The Triangle holds are each input's own: a Local hold taken while the wheel's pause is on writes
// nothing to the wheel's pause, so a DLNA folder entered afterwards still starts held, and the
// wheel's resume is what releases it.
static void testUserPausedIsolation(const std::string& r) {
  MusicLibrary lib;
  lib.scan(r, {}, "Spotify", {});  // 0 Spotify, 1 Local (a.mp3), 2 Chill
  CHECK(lib.addDlnaFolder("DLNA"));  // 3 DLNA
  if (lib.folders().size() != 4) return;
  PcmPipeline pipe(48000, {48000, 2});
  RecMeta out;
  std::atomic<bool> muted{false};
  std::string name;
  PauseAction pa = PauseAction::None;
  StationSwitch::Display d;
  d.setName = [&](const std::string& n) { name = n; };
  d.setControlsFn = [&](bool, PauseAction p) { pa = p; };
  FilePlayer files(lib, nullptr);
  StationSwitch sw(lib, files, pipe, {&out}, std::move(d), {}, "");
  RecSpotify sp, dl;
  sw.setSpotify(&sp, &muted);
  sw.setDlna(&dl, [](bool) {});
  sw.start(0);
  sw.setPaused(true);  // the wheel's pause, on Spotify
  CHECK(sp.pauses == 1);
  sw.selectFolder(1);  // Local, with a song on the wheel
  sw.onFileTrack({"Sine Song", "Test Artist", "", "", "", 0});
  CHECK(name == "Local (paused)" && pa == PauseAction::Play);

  // Triangle with the wheel's pause on: Local's own flag is the only one it touches, and the wheel's
  // pause still holds, so nothing visible changes.
  sw.togglePaused();
  CHECK(name == "Local (paused)" && pa == PauseAction::Play);

  // Away and into DLNA: the wheel's pause came along, so the renderer is entered paused.
  sw.nextFolder();  // -> Chill
  sw.nextFolder();  // -> DLNA
  CHECK(sw.folder() == 3 && dl.pauses == 1 && dl.plays == 0);

  // The wheel's resume is what releases it.
  sw.setPaused(false);
  CHECK(dl.plays == 1);
}

// Spotify's pending Triangle intent: reconcilePending() expires an unconfirmed one with no Soloist event
// and repaints; it survives leaving and re-entering Spotify until it runs out; a late "paused" echo
// of a pause-then-play double tap does not flush, while a confirmed pause does.
static void testSpotifyPendingExpiry(const std::string& r) {
  MusicLibrary lib;
  lib.scan(r, {}, "Spotify", {});  // 0 Spotify, 1 Local, 2 Chill
  PcmPipeline pipe(48000, {48000, 2});
  RecMeta out;
  std::atomic<bool> muted{false};
  std::atomic<int64_t> fakeNow{1000};
  std::string name;
  PauseAction pa = PauseAction::None;
  StationSwitch::Display d;
  d.setName = [&](const std::string& n) { name = n; };
  d.setControlsFn = [&](bool, PauseAction p) { pa = p; };
  FilePlayer files(lib, nullptr);
  RecSpotify sp;
  StationSwitch sw(lib, files, pipe, {&out}, std::move(d), {}, "");
  sw.setSpotify(&sp, &muted);
  sw.setClockForTest([&] { return fakeNow.load(); });
  sw.start(0);
  MetadataSink& m = sw.spotifyMeta();
  m.onLink(SourceLink::Ready);
  m.onNowPlaying({"Song", "Artist", "", "", "spotify:track:1", 0});
  m.onPlaybackState(true);
  CHECK(name == "Spotify" && pa == PauseAction::Pause);

  // 1. A Triangle pause at t=1000 is pending. Before it runs out, reconcilePending() changes nothing.
  sw.togglePaused();
  CHECK(sp.pauses == 1 && name == "Spotify (paused)" && pa == PauseAction::Play);
  fakeNow = 1000 + 2999;
  sw.reconcilePending();
  CHECK(name == "Spotify (paused)" && pa == PauseAction::Play);

  // 2. It runs out with no Soloist event at all: reconcilePending repaints Soloist's own state.
  fakeNow = 1000 + 3000;
  sw.reconcilePending();
  CHECK(name == "Spotify" && pa == PauseAction::Pause);
  const size_t sent = out.npCount();
  sw.reconcilePending();  // nothing pending: nothing sent
  CHECK(name == "Spotify" && out.npCount() == sent);

  // 3. A pending intent survives leaving Spotify and coming back, until it is confirmed or runs out.
  fakeNow = 5000;
  sw.togglePaused();  // pending pause at 5000
  CHECK(sp.pauses == 2 && name == "Spotify (paused)");
  sw.nextFolder();  // -> Local: no resume is armed for the pending pause
  CHECK(sw.folder() == 1 && sp.pauses == 2 && sp.plays == 0);
  fakeNow = 6000;
  sw.selectFolder(0);  // back to Spotify one second on: the intent still stands
  CHECK(sw.folder() == 0 && sp.plays == 0 && name == "Spotify (paused)" && pa == PauseAction::Play);
  m.onPlaybackState(false);  // Soloist's echo confirms it

  // 4. Pause-then-play double tap: the late "paused" echo of the first tap does not flush, and the
  // play intent still shows; a confirmed pause (no double tap) does flush.
  m.onPlaybackState(true);
  sw.togglePaused();  // pending pause
  sw.togglePaused();  // pending play, before any echo
  const uint64_t flushBefore = pipe.flushGeneration();
  m.onPlaybackState(false);  // the late "paused" echo of the first tap
  CHECK(pipe.flushGeneration() == flushBefore);
  CHECK(name == "Spotify" && pa == PauseAction::Pause);
  m.onPlaybackState(true);  // the play echo settles it
  CHECK(name == "Spotify" && pa == PauseAction::Pause);
  sw.togglePaused();  // a pause, then its echo
  const uint64_t flushPause = pipe.flushGeneration();
  m.onPlaybackState(false);
  CHECK(pipe.flushGeneration() > flushPause && name == "Spotify (paused)");
}

// A track announced by a Files folder that is no longer current is dropped: it neither replaces
// the current folder's song on the wheel nor the song cached for that folder.
static void testStaleFileTrack(const std::string& r) {
  MusicLibrary lib;
  lib.scan(r, {}, "Spotify", {});  // 0 Spotify, 1 Local, 2 Chill
  PcmPipeline pipe(48000, {48000, 2});
  RecMeta out;
  FilePlayer files(lib, nullptr);
  StationSwitch sw(lib, files, pipe, {&out}, {}, {}, "");
  RecSpotify sp;
  std::atomic<bool> muted{false};
  sw.setSpotify(&sp, &muted);
  sw.start(2);  // Chill
  sw.onFileTrack({"Good Song", "Good Artist", "", "", "", 0}, 2);  // the current folder: accepted
  CHECK(out.last().title == "Good Song");
  const size_t before = out.npCount();
  sw.onFileTrack({"Stale Song", "Stale Artist", "", "", "", 0}, 1);  // Local: no longer current
  CHECK(out.npCount() == before && out.last().title == "Good Song");
  sw.selectFolder(0);
  sw.selectFolder(2);  // back on Chill: its own song again, not the stale one
  CHECK(sw.folder() == 2 && out.last().title == "Good Song" && out.last().artist == "Good Artist");
  sw.onFileTrack({"Next Song", "", "", "", "", 0}, 2);  // the current folder's song is accepted
  CHECK(out.last().title == "Next Song");
}

// setOnTrackFolder: each song comes with its folder index, and the plain callback is not used
// while the folder callback is set.
static void testFilePlayerFolderCallback(const std::string& r) {
  MusicLibrary lib;
  lib.scan(r, {}, "Spotify", {});  // 2 Chill: b.flac, c.ogg
  PcmPipeline pipe(48000, {48000, 2});
  std::atomic<bool> running{true};
  std::atomic<int> folderSeen{-1};
  std::atomic<int> plainCalls{0};
  FilePlayer files(lib, [&](const NowPlaying&) { ++plainCalls; });
  files.setOnTrackFolder([&](int f, const NowPlaying& np) {
    if (!np.title.empty()) folderSeen = f;
  });
  files.activate(2);
  std::thread ft([&] { files.run(pipe, running); });
  CHECK(waitFor([&] { return folderSeen.load() == 2; }));
  CHECK(plainCalls == 0);
  running = false;
  ft.join();
}

// Skip is flushed on the paused skip too (pre-skip audio never plays on resume). togglePaused()
// itself flushes nothing; next() while held does.
static void testLocalPausedSkipFlush(const std::string& r) {
  MusicLibrary lib;
  lib.scan(r, {}, "Spotify", {});  // 2 Chill: b.flac "Flac Title", c.ogg "Ogg Title"
  PcmPipeline pipe(48000, {48000, 2});
  RecMeta out;
  std::atomic<bool> running{true};
  StationSwitch* swp = nullptr;
  FilePlayer files(lib, [&](const NowPlaying& np) {
    if (swp) swp->onFileTrack(np);
  });
  StationSwitch sw(lib, files, pipe, {&out}, {}, {}, "");
  swp = &sw;
  sw.start(2);
  std::thread ft([&] { files.run(pipe, running); });
  CHECK(waitFor([&] { return !out.last().title.empty(); }));
  const uint64_t g0 = pipe.flushGeneration();
  sw.togglePaused();
  CHECK(pipe.flushGeneration() == g0);
  std::this_thread::sleep_for(100ms);
  const std::string before = out.last().title;
  const uint64_t g1 = pipe.flushGeneration();
  CHECK(g1 == g0);
  sw.next();  // the skip while held
  CHECK(waitFor([&] { const auto t = out.last().title; return !t.empty() && t != before; }));
  CHECK(pipe.flushGeneration() > g1);
  running = false;
  ft.join();
}

// The Local input's name is sent only when it changes (a song change never resends it), and Skip
// is offered on a Files folder with songs before its first song is announced.
static void testLocalDisplayPolish(const std::string& r) {
  MusicLibrary lib;
  lib.scan(r, {}, "Spotify", {});  // 0 Spotify, 1 Local (a.mp3)
  PcmPipeline pipe(48000, {48000, 2});
  RecMeta out;
  int nameSends = 0;
  std::string name;
  PauseAction pa = PauseAction::Pause;
  bool skippable = false;
  StationSwitch::Display d;
  d.setName = [&](const std::string& n) {
    name = n;
    ++nameSends;
  };
  d.setControlsFn = [&](bool s, PauseAction p) {
    skippable = s;
    pa = p;
  };
  FilePlayer files(lib, nullptr);
  StationSwitch sw(lib, files, pipe, {&out}, std::move(d), {}, "");
  RecSpotify sp;
  std::atomic<bool> muted{false};
  sw.setSpotify(&sp, &muted);
  sw.start(1);
  CHECK(name == "Local" && skippable && pa == PauseAction::None);  // no song yet: Skip on, no Triangle
  const int sendsAfterEntry = nameSends;
  sw.onFileTrack({"Sine Song", "Test Artist", "", "", "", 0}, 1);
  sw.onFileTrack({"Sine Song", "Test Artist", "", "", "", 0}, 1);
  CHECK(nameSends == sendsAfterEntry);  // repeated songs: the name is not sent again
  CHECK(name == "Local" && skippable && pa == PauseAction::Pause);
}

// The AirPlay hold is the listener's and outlives the sender. A disconnected receiver always reads
// "Waiting for AirPlay" with no Triangle hint, even while the fake sender keeps its pause across the
// disconnect. A reconnect without DACP (canSkip false) comes back held (Play), and Triangle releases the
// listener's hold with no DACP needed. Unbinding clears the hold and the receiver's state; a new
// receiver starts unheld.
static void testAirPlayHoldAcrossDisconnect() {
  char tmpl[] = "/tmp/sr_airplay_hold_XXXXXX";
  const std::string root = mkdtemp(tmpl);
  const std::string r = root + "/radio";
  mkdir(r.c_str(), 0777);
  copyFile(g_assets + "/a.mp3", r + "/a.mp3");  // songs right in radio/: the Local input

  MusicLibrary lib;
  lib.scan(r, {}, "Spotify", {});  // 0 Spotify, 1 Local
  CHECK(lib.addAirPlayFolder());   // 2 AirPlay
  if (lib.folders().size() != 3) {
    std::system(("rm -rf '" + root + "'").c_str());
    return;
  }

  PcmPipeline pipe(48000, {48000, 2});
  RecMeta out;
  std::atomic<bool> muted{false};
  std::string name;
  PauseAction pa = PauseAction::None;
  bool skippable = false;
  StationSwitch::Display d;
  d.setName = [&](const std::string& n) { name = n; };
  d.setControlsFn = [&](bool s, PauseAction p) {
    skippable = s;
    pa = p;
  };
  FilePlayer files(lib, nullptr);
  RecSpotify sp, ap, ap2;
  StationSwitch sw(lib, files, pipe, {&out}, std::move(d), {}, "");
  sw.setSpotify(&sp, &muted);
  sw.setAirPlay(&ap, [](bool) {});
  sw.start(2);

  StationSwitch::AirPlayInfo info;
  info.connected = true;
  info.playing = true;
  info.title = "Song";
  info.canSkip = true;
  sw.onAirPlayState(info);
  CHECK(name == "AirPlay" && pa == PauseAction::Pause && skippable);
  sw.togglePaused();  // the listener's hold
  CHECK(ap.pauses == 1 && name == "AirPlay (paused)" && pa == PauseAction::Play);

  // The sender drops, still paused (the fake keeps its pause across the disconnect).
  info.connected = false;
  info.playing = false;
  info.paused = true;
  info.canSkip = false;
  sw.onAirPlayState(info);
  CHECK(out.last().title == "Waiting for AirPlay" && name == "AirPlay" && pa == PauseAction::None && !skippable);
  CHECK(!out.lastPlayback());

  // Back without DACP, still paused by the sender: the hold is shown, so Play.
  info.connected = true;
  info.playing = true;
  sw.onAirPlayState(info);
  CHECK(name == "AirPlay (paused)" && pa == PauseAction::Play && !out.lastPlayback());

  // Triangle releases the listener's hold; that needs no DACP. The sender's own pause still holds.
  sw.togglePaused();
  CHECK(ap.plays == 1 && ap.pauses == 1);
  CHECK(name == "AirPlay (paused)" && pa == PauseAction::Play);
  info.paused = false;  // the phone resumes it
  sw.onAirPlayState(info);
  CHECK(name == "AirPlay" && pa == PauseAction::None && out.lastPlayback());

  // With DACP up, a new hold is taken and released as usual.
  info.canSkip = true;
  sw.onAirPlayState(info);
  CHECK(name == "AirPlay" && pa == PauseAction::Pause);
  sw.togglePaused();
  CHECK(ap.pauses == 2 && name == "AirPlay (paused)" && pa == PauseAction::Play);

  // Unbinding clears the hold and the receiver's state: the wheel reads "Waiting for AirPlay", and
  // nothing reaches the old receiver.
  sw.setAirPlay(nullptr, nullptr);
  CHECK(out.last().title == "Waiting for AirPlay" && name == "AirPlay" && pa == PauseAction::None);
  sw.togglePaused();
  sw.setPaused(false);
  CHECK(ap.pauses == 2 && ap.plays == 1 && ap.nexts == 0);

  // A new receiver starts unheld: its sender's play shows plainly, and Triangle pauses it.
  sw.setAirPlay(&ap2, [](bool) {});
  info.paused = false;
  info.playing = true;
  info.canSkip = true;
  sw.onAirPlayState(info);
  CHECK(name == "AirPlay" && pa == PauseAction::Pause);
  sw.togglePaused();
  CHECK(ap2.pauses == 1 && ap.pauses == 2 && name == "AirPlay (paused)");

  std::system(("rm -rf '" + root + "'").c_str());
}

int main(int argc, char** argv) {
  g_assets = argc > 1 ? argv[1] : "tests/assets/music";
  testDecoders();
  testId3();
  const std::string r = makeRadio();
  testLibrary(r);
  testLibraryDedup();
  testSwitch(r);
  testSpotifyStates(r);
  testDlnaLibrary(r);
  testDlnaShownCollisionDefault();
  testDlnaFolderFull();
  testDlnaSwitch();
  testAirPlayLibrary(r);
  testAirPlayShownCollisionDefault();
  testAirPlayFolderFull();
  testAirPlaySwitch();
  testAirPlayToggle(r);
  testLiveGainsAndSelect(r);
  testInputEnabled(r);
  testAirPlayControls();
  testAirPlayDisableKeepsSender();
  testAirPlaySkipGate();
  testAirPlayPauseCarry();
  testAirPlayGain(r);
  testLocalPause(r);
  testLocalPauseSkip(r);
  testSpotifyPauseToggle(r);
  testAirPlayTogglePause(r);
  testDlnaTogglePause(r);
  testTogglePausedSilentIdle(r);
  testUserPausedIsolation(r);
  testSpotifyPendingExpiry(r);
  testStaleFileTrack(r);
  testFilePlayerFolderCallback(r);
  testLocalDisplayPolish(r);
  testLocalPausedSkipFlush(r);
  testAirPlayHoldAcrossDisconnect();
  std::system(("rm -rf '" + r.substr(0, r.rfind('/')) + "'").c_str());
  if (g_fail) {
    std::fprintf(stderr, "%d check(s) failed\n", g_fail);
    return 1;
  }
  std::puts("music: all checks passed");
  return 0;
}
