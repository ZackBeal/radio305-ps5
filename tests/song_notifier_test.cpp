// SongNotifier: only real songs, each once, only after they've stayed the settle time.
#undef NDEBUG
#include <cassert>
#include <chrono>
#include <cstdio>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "sink/song_notifier.hpp"

using namespace sr;
using namespace std::chrono_literals;

struct Sent {
  std::mutex mu;
  std::vector<std::string> v;
  std::vector<std::string> get() {
    std::lock_guard<std::mutex> l(mu);
    return v;
  }
};

static NowPlaying song(const char* t, const char* a, const char* id) { return {t, a, "", "", id, 0}; }

int main() {
  Sent sent;
  {
    SongNotifier n([&](const std::string& s) { std::lock_guard<std::mutex> l(sent.mu); sent.v.push_back(s); }, 0.1);
    n.onNowPlaying(song("Starting...", "", ""));  // a status line: never announced
    n.onNowPlaying(song("A", "Artist A", "spotify:track:a"));
    std::this_thread::sleep_for(250ms);
    assert(sent.get().size() == 1 && sent.get()[0] == "\xE2\x99\xAB A \xE2\x80\x94 Artist A");
    n.onNowPlaying(song("A", "Artist A", "spotify:track:a"));  // the same song again: not again
    std::this_thread::sleep_for(250ms);
    assert(sent.get().size() == 1);
    // quick skips: only where you land
    n.onNowPlaying(song("B", "x", "spotify:track:b"));
    std::this_thread::sleep_for(20ms);
    n.onNowPlaying(song("C", "x", "spotify:track:c"));
    std::this_thread::sleep_for(20ms);
    n.onNowPlaying(song("D", "", "/data/music/d.mp3"));
    std::this_thread::sleep_for(250ms);
    assert(sent.get().size() == 2 && sent.get()[1] == "\xE2\x99\xAB D");  // no artist: no dash
    // a status line cancels a pending song
    n.onNowPlaying(song("E", "x", "spotify:track:e"));
    n.onNowPlaying(song("Nothing playing", "In Spotify, play on \"PS5 Radio\"", ""));
    std::this_thread::sleep_for(250ms);
    assert(sent.get().size() == 2);
    // back to an earlier song after another one was announced: announced again
    n.onNowPlaying(song("A", "Artist A", "spotify:track:a"));
    std::this_thread::sleep_for(250ms);
    assert(sent.get().size() == 3 && sent.get()[2].find(" A ") != std::string::npos);
  }  // the destructor stops the thread with nothing pending
  std::puts("song_notifier: all checks passed");
  return 0;
}
