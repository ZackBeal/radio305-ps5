// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 ZackBeal
#include "file_player.hpp"

#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <mutex>
#include <random>
#include <thread>

#include "../audio/resampler.hpp"
#include "../platform/platform.hpp"
#include "audio_decoder.hpp"

namespace sr {
namespace {
// A cancelable wait: returns early (within ~100 ms) once `running` goes false.
// FilePlayer has no stop cv member, so a file-local cv is used with short slices.
std::mutex gWaitMx;
std::condition_variable gWaitCv;
void waitWhileRunning(const std::atomic<bool>& running, std::chrono::milliseconds total) {
  const auto deadline = std::chrono::steady_clock::now() + total;
  std::unique_lock<std::mutex> l(gWaitMx);
  while (running.load()) {
    if (gWaitCv.wait_for(l, std::chrono::milliseconds(100), [&] { return !running.load(); })) break;
    if (std::chrono::steady_clock::now() >= deadline) break;
  }
}
}  // namespace

FilePlayer::FilePlayer(const MusicLibrary& lib, TrackFn onTrack) : lib_(lib), onTrack_(std::move(onTrack)) {
  std::mt19937 rng{std::random_device{}()};
  for (const auto& f : lib_.folders()) {
    Place p;
    for (size_t i = 0; i < f.tracks.size(); ++i) p.order.push_back(i);
    if (lib_.settings().shuffle) std::shuffle(p.order.begin(), p.order.end(), rng);
    places_.push_back(std::move(p));
  }
}

void FilePlayer::setOnTrackFolder(std::function<void(int, const NowPlaying&)> cb) { onTrackFolder_ = std::move(cb); }

void FilePlayer::activate(int folder) {
  if (folder >= 0 && (size_t(folder) >= places_.size() || places_[size_t(folder)].order.empty())) folder = -1;
  want_ = folder;
}

void FilePlayer::run(PcmPipeline& pipe, const std::atomic<bool>& running) {
  using namespace std::chrono_literals;
  int cur = -1;  // folder now open
  std::unique_ptr<AudioDecoder> dec;
  std::unique_ptr<LinearResampler> rs;
  uint64_t frame = 0;  // decoded frames of the open song
  std::vector<int16_t> raw, st, out;
  std::vector<int16_t> pending;  // resampled, not yet accepted by the pipeline
  int failures = 0;

  auto close = [&] {
    if (cur >= 0 && dec) places_[size_t(cur)].frame = frame;
    dec.reset();
    pending.clear();
  };
  // The song's announcement: with its folder index when the owner asked for it.
  auto announce = [&](const NowPlaying& np) {
    if (onTrackFolder_)
      onTrackFolder_(cur, np);
    else if (onTrack_)
      onTrack_(np);
  };

  while (running) {
    const int want = want_;
    if (want != cur) {
      close();
      cur = want;
      skip_.store(0);  // a Next/Prev asked in the old folder must not leak into this one
      if (cur >= 0) {
        const auto& p = places_[size_t(cur)];
        logf("music: folder %d \"%s\": song %zu/%zu", cur, lib_.folders()[size_t(cur)].shown.c_str(), p.pos + 1,
             p.order.size());
      }
    }
    if (cur < 0) {
      std::this_thread::sleep_for(50ms);
      continue;
    }
    Place& pl = places_[size_t(cur)];
    if (const int s = skip_.exchange(0)) {
      dec.reset();
      pending.clear();
      pl.frame = 0;
      pl.pos = (pl.pos + pl.order.size() + size_t(s > 0 ? 1 : pl.order.size() - 1)) % pl.order.size();
      // Flushing on every skip, a paused one included, is intentional: audio from before the skip
      // must never play when the listener resumes.
      pipe.requestFlush();
    }
    if (!dec) {
      const std::string& path = lib_.folders()[size_t(cur)].tracks[pl.order[pl.pos]];
      std::string err;
      dec = AudioDecoder::open(path, lib_.settings().tags, err);
      if (!dec) {
        logf("music: %s: %s", path.c_str(), err.c_str());
        pl.frame = 0;
        pl.pos = (pl.pos + 1) % pl.order.size();
        if (++failures >= int(pl.order.size())) {  // nothing in this folder plays: don't spin
          failures = 0;
          waitWhileRunning(running, std::chrono::milliseconds(5000));
        }
        continue;
      }
      failures = 0;
      frame = 0;
      if (pl.frame && dec->seek(pl.frame)) frame = pl.frame;
      rs = std::make_unique<LinearResampler>(dec->rate(), kRate);
      NowPlaying np;
      np.title = dec->title, np.artist = dec->artist;
      if (np.title.empty()) titleFromFileName(path, np.title, np.artist);
      np.album = lib_.folders()[size_t(cur)].shown;
      np.trackId = path;
      reannounce_ = false;
      announce(np);
      logf("music: playing %s (%u Hz, %u ch)%s", path.c_str(), dec->rate(), dec->channels(),
           frame ? " (resumed)" : "");
    } else if (reannounce_.exchange(false)) {
      NowPlaying np;
      const std::string& path = lib_.folders()[size_t(cur)].tracks[pl.order[pl.pos]];
      np.title = dec->title, np.artist = dec->artist;
      if (np.title.empty()) titleFromFileName(path, np.title, np.artist);
      np.album = lib_.folders()[size_t(cur)].shown;
      np.trackId = path;
      announce(np);
    }
    // Paused: the song above is still announced (Next/Prev and re-entry show it), but no audio
    // is decoded or pushed.
    if (paused_) {
      std::this_thread::sleep_for(50ms);
      continue;
    }

    if (pending.empty()) {
      constexpr size_t kChunk = 2048;
      const uint32_t ch = dec->channels();
      raw.resize(kChunk * ch);
      const size_t got = dec->read(raw.data(), kChunk);
      if (!got) {  // end of song
        dec.reset();
        pl.frame = 0;
        pl.pos = (pl.pos + 1) % pl.order.size();
        continue;
      }
      frame += got;
      st.resize(got * 2);
      for (size_t i = 0; i < got; ++i) {  // to stereo: mono doubles, extra channels are dropped
        st[i * 2] = raw[i * ch];
        st[i * 2 + 1] = raw[i * ch + (ch > 1 ? 1 : 0)];
      }
      out.resize((got * kRate / dec->rate() + 4) * 2);
      size_t used = 0, made = 0, off = 0;
      while (off < got) {  // the resampler may stop short of the input end
        made += rs->process(st.data() + off * 2, got - off, out.data() + made * 2, out.size() / 2 - made, &used);
        if (!used) break;
        off += used;
      }
      pending.assign(out.begin(), out.begin() + long(made * 2));
    }
    // Backpressure: while the game isn't taking audio (paused, off air) we wait here,
    // so the song keeps its place instead of running on.
    const size_t bytes = pending.size() * 2;
    const size_t took = pipe.pushInput(reinterpret_cast<const uint8_t*>(pending.data()), bytes);
    if (took) pending.erase(pending.begin(), pending.begin() + long(took / 2));
    if (took < bytes) std::this_thread::sleep_for(5ms);
  }
  close();
}

}  // namespace sr
