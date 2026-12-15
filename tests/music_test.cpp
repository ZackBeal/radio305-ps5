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
  int covers = 0;
  void onNowPlaying(const NowPlaying& n) override {
    std::lock_guard<std::mutex> lk(mx);
    np.push_back(n);
  }
  void onCoverArt(const std::vector<uint8_t>&) override { ++covers; }
  NowPlaying last() {
    std::lock_guard<std::mutex> lk(mx);
    return np.empty() ? NowPlaying{} : np.back();
  }
};
struct RecSpotify : Controllable {
  std::atomic<int> nexts{0}, pauses{0}, plays{0};
  void next() override { ++nexts; }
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

int main(int argc, char** argv) {
  g_assets = argc > 1 ? argv[1] : "tests/assets/music";
  testDecoders();
  testId3();
  const std::string r = makeRadio();
  testLibrary(r);
  testSwitch(r);
  testSpotifyStates(r);
  std::system(("rm -rf '" + r.substr(0, r.rfind('/')) + "'").c_str());
  if (g_fail) {
    std::fprintf(stderr, "%d check(s) failed\n", g_fail);
    return 1;
  }
  std::puts("music: all checks passed");
  return 0;
}
