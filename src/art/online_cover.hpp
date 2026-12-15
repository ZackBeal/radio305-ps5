// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 ZackBeal
#pragma once
// Album art for local songs that carry none, looked up online by artist and title (opt-in:
// online_covers=1, since it sends both to the service). Two sources (cover_source=):
// - deezer (default): Deezer's free, keyless search ranks by popularity; the first hit by the same
//   artist wins (its album's 250 px cover). Simple; for a classic that can be a greatest-hits album.
// - musicbrainz: MusicBrainz's recording search (open data) + the Cover Art Archive, ranked
//   towards the original release (see releaseGroups); at most one search a second, as it asks.
// HTTPS. One search + one picture per song, cached on the console (a miss too), so every song is
// looked up once.
#include <atomic>
#include <chrono>
#include <cstdint>
#include <functional>
#include <mutex>
#include <string>
#include <vector>

namespace sr {

class OnlineCovers {
 public:
  // GET with redirects followed: the body on 200, else empty; *status = the HTTP status (0 = no answer).
  using Fetch = std::function<std::vector<uint8_t>(const std::string& url, int* status)>;
  enum class Source { None = 0, Deezer = 1, MusicBrainz = 2 };
  OnlineCovers(Fetch fetch, std::string cacheDir, Source source = Source::Deezer)
      : fetch_(std::move(fetch)), dir_(std::move(cacheDir)), source_(source) {}

  // The cover's encoded bytes (JPEG / PNG) for a song; false = none found (or offline). Blocking.
  bool find(const std::string& artist, const std::string& title, std::vector<uint8_t>& image);

  // The lookup source, changeable live while find() runs on the art thread.
  // Switching source clears any offline retry pause left by the old source.
  void setSource(Source s);
  Source source() const { return source_.load(std::memory_order_acquire); }
  static const char* sourceName(Source s);

  // Exposed for tests.
  // strict = only official album / single releases, no compilations, live recordings or DJ mixes
  static std::string searchUrl(const std::string& artist, const std::string& title, bool strict);
  // The release groups of the confident matches, best first: by the requested artist (not a cover
  // version), credited to them (not "Various Artists"), plain before remix / soundtrack before
  // compilation / live, album before single, official, then the earliest (the original release).
  static std::vector<std::string> releaseGroups(const std::string& json, size_t max, const std::string& artist);
  static std::string coverUrl(const std::string& releaseGroup);
  // Deezer: the search URL (strict = artist:"" track:"" fields), the first hit's cover by the artist.
  static std::string deezerUrl(const std::string& artist, const std::string& title, bool strict);
  static std::string deezerCover(const std::string& json, const std::string& artist);
  static std::string cacheName(const std::string& artist, const std::string& title, Source s = Source::Deezer);
  static constexpr int kMinScore = 90;  // MusicBrainz's match score (0..100): below = not this song

 private:
  bool findMusicBrainz(const std::string& artist, const std::string& title, std::vector<uint8_t>& image, bool& answered);
  bool findDeezer(const std::string& artist, const std::string& title, std::vector<uint8_t>& image, bool& answered);
  Fetch fetch_;
  std::string dir_;
  mutable std::mutex mu_;  // guards retryAt_ and lastSearch_ (briefly; never over fetch_)
  std::atomic<Source> source_;
  double retryAt_ = 0;     // after a network failure: not before this (steady seconds)
  double lastSearch_ = -10;
};

}  // namespace sr
