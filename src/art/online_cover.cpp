// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 ZackBeal
#include "online_cover.hpp"
#include "online_covers_cancel.hpp"

#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>
#include <cctype>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <thread>

#include "../platform/platform.hpp"
#include "../third_party/nlohmann/json.hpp"

namespace sr {

namespace {
std::string enc(const std::string& s) {  // URL query encoding
  static const char* hex = "0123456789ABCDEF";
  std::string o;
  for (unsigned char c : s) {
    if (std::isalnum(c) || c == '-' || c == '_' || c == '.' || c == '~') o += char(c);
    else o += '%', o += hex[c >> 4], o += hex[c & 15];
  }
  return o;
}
std::string lucene(const std::string& s) {  // a quoted Lucene phrase: escape \ and "
  std::string o;
  for (char c : s) {
    if (c == '\\' || c == '"') o += '\\';
    o += c;
  }
  return o;
}
std::string lower(std::string s) {
  for (auto& c : s) c = char(std::tolower(static_cast<unsigned char>(c)));
  return s;
}
double nowS() { return std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch()).count(); }
}  // namespace

void OnlineCovers::setSource(Source s) {
  std::lock_guard<std::mutex> l(mu_);
  if (s == source_.load(std::memory_order_acquire)) return;
  source_.store(s, std::memory_order_release);
  retryAt_ = {};
}

const char* OnlineCovers::sourceName(Source s) {
  switch (s) {
    case Source::Deezer:
      return "deezer";
    case Source::MusicBrainz:
      return "musicbrainz";
    case Source::None:
      return "none";
  }
  return "none";
}

std::string OnlineCovers::searchUrl(const std::string& artist, const std::string& title, bool strict) {
  std::string q = "recording:\"" + lucene(title) + "\"";
  if (!artist.empty()) q += " AND artist:\"" + lucene(artist) + "\"";
  if (strict)
    q += " AND status:official AND (primarytype:album OR primarytype:single) AND NOT secondarytype:compilation"
         " AND NOT secondarytype:live AND NOT secondarytype:dj-mix";
  return "https://musicbrainz.org/ws/2/recording/?fmt=json&limit=25&query=" + enc(q);
}

namespace {
std::string norm(const std::string& s) {  // lower-case letters and digits only: "AC/DC" == "acdc"
  std::string o;
  for (unsigned char c : s)
    if (std::isalnum(c)) o += char(std::tolower(c));
  return o;
}
// An artist credit: each credited name, and the whole line ("A feat. B").
std::vector<std::string> credit(const nlohmann::json& o) {
  std::vector<std::string> v;
  std::string line;
  if (o.is_object() && o.contains("artist-credit") && o["artist-credit"].is_array())
    for (const auto& a : o["artist-credit"])
      if (a.is_object()) v.push_back(a.value("name", "")), line += a.value("name", "") + a.value("joinphrase", "");
  if (v.size() > 1) v.push_back(line);
  return v;
}
// The requested artist (maybe "A feat. B", "A & B", "A, B") against a credit: some part of it
// is exactly one of the credited names. "ABBA" != "ABBA-esque".
bool sameArtist(const std::string& want, const std::vector<std::string>& got) {
  std::vector<std::string> parts{want};
  std::string low = want;
  for (auto& c : low) c = char(std::tolower(static_cast<unsigned char>(c)));
  for (const char* sep : {" feat. ", " feat ", " ft. ", " ft ", " featuring ", " & ", " and ", ", ", " x ", " with "}) {
    for (size_t p = 0, q; (q = low.find(sep, p)) != std::string::npos; p = q + std::strlen(sep)) {
      parts.push_back(want.substr(0, q));
      parts.push_back(want.substr(q + std::strlen(sep)));
    }
  }
  for (const auto& w : parts)
    for (const auto& g : got)
      if (!norm(w).empty() && norm(w) == norm(g)) return true;
  return false;
}
}  // namespace

std::vector<std::string> OnlineCovers::releaseGroups(const std::string& text, size_t max, const std::string& artist) {
  struct C {
    std::string id, date;
    int rank;
    size_t order;
  };
  std::vector<C> c;
  const auto j = nlohmann::json::parse(text, nullptr, false);
  if (j.is_discarded() || !j.is_object() || !j.contains("recordings") || !j["recordings"].is_array()) return {};
  size_t order = 0;
  for (const auto& r : j["recordings"]) {
    if (!r.is_object() || r.value("score", 0) < kMinScore || !r.contains("releases") || !r["releases"].is_array()) continue;
    const auto recArtist = credit(r);
    if (!artist.empty() && !recArtist.empty() && !sameArtist(artist, recArtist)) continue;  // a cover version
    for (const auto& rel : r["releases"]) {
      if (!rel.is_object() || !rel.contains("release-group") || !rel["release-group"].is_object()) continue;
      const auto& rg = rel["release-group"];
      const std::string id = rg.value("id", ""), type = rg.value("primary-type", "");
      if (id.size() != 36) continue;
      int rank = 0;
      const auto relArtist = credit(rel);  // absent = the recording's artist
      if (!relArtist.empty() && !artist.empty() && !sameArtist(artist, relArtist)) rank += 40;  // "Various Artists"
      int sec = 0;
      if (rg.contains("secondary-types") && rg["secondary-types"].is_array())
        for (const auto& t : rg["secondary-types"]) {
          const std::string v = t.is_string() ? t.get<std::string>() : "";
          sec = std::max(sec, v == "Compilation" ? 12 : v == "Live" || v == "DJ-mix" ? 16 : 8);  // remix, soundtrack, ...
        }
      rank += sec;
      rank += type == "Album" ? 0 : type == "Single" || type == "EP" ? 2 : 6;
      if (rel.value("status", "") != "Official") rank += 20;
      std::string date = rel.value("date", "");
      if (date.empty()) date = "9999";
      c.push_back({id, date, rank, order++});
    }
  }
  std::stable_sort(c.begin(), c.end(), [](const C& a, const C& b) { return a.rank != b.rank ? a.rank < b.rank : a.date < b.date; });
  std::vector<std::string> out;
  for (const auto& x : c)
    if (std::find(out.begin(), out.end(), x.id) == out.end() && out.size() < max) out.push_back(x.id);
  return out;
}

std::string OnlineCovers::coverUrl(const std::string& rg) {
  return "https://coverartarchive.org/release-group/" + rg + "/front-250";
}

std::string OnlineCovers::cacheName(const std::string& artist, const std::string& title, Source src) {
  uint64_t h = 1469598103934665603ull;  // FNV-1a over "artist\ntitle", lower case
  for (unsigned char c : lower(artist) + "\n" + lower(title)) h = (h ^ c) * 1099511628211ull;
  char b[24];
  const char* suffix = src == Source::Deezer ? ".dz" : src == Source::MusicBrainz ? ".v2" : ".none";
  std::snprintf(b, sizeof b, "%016llx%s", static_cast<unsigned long long>(h), suffix);
  return b;
}

std::string OnlineCovers::deezerUrl(const std::string& artist, const std::string& title, bool strict) {
  std::string q;
  if (strict && !artist.empty()) q = "artist:\"" + lucene(artist) + "\" track:\"" + lucene(title) + "\"";
  else q = artist.empty() ? title : artist + " " + title;
  return "https://api.deezer.com/search?limit=10&q=" + enc(q);
}

std::string OnlineCovers::deezerCover(const std::string& text, const std::string& artist) {
  const auto j = nlohmann::json::parse(text, nullptr, false);
  if (j.is_discarded() || !j.is_object() || !j.contains("data") || !j["data"].is_array()) return {};
  for (const auto& t : j["data"]) {
    if (!t.is_object() || !t.contains("album") || !t["album"].is_object()) continue;
    const std::string name = t.contains("artist") && t["artist"].is_object() ? t["artist"].value("name", "") : "";
    if (!artist.empty() && !sameArtist(artist, {name})) continue;  // a cover version / another artist
    std::string url = t["album"].value("cover_medium", "");
    if (url.rfind("http://", 0) == 0) url = "https://" + url.substr(7);
    if (url.rfind("https://", 0) == 0 && url.find(".dzcdn.net/") != std::string::npos) return url;
  }
  return {};
}

bool OnlineCovers::find(const std::string& artist, const std::string& title, std::vector<uint8_t>& image) {
  image.clear();
  if (online_covers_cancel::stopping()) return false;
  const Source src = source();
  if (src == Source::None) return false;
  if (title.empty() || !fetch_) return false;
  double retryAt;
  {
    std::lock_guard<std::mutex> l(mu_);
    retryAt = retryAt_;
  }
  const std::string path = dir_ + "/" + cacheName(artist, title, src);
  static constexpr size_t kMaxCachedBytes = 2u << 20;  // 2 MiB; matches on-fetch cap
  struct stat st {};
  if (::stat(path.c_str(), &st) == 0) {
    if (static_cast<size_t>(st.st_size) > kMaxCachedBytes) {
      SR_LOGT(sr::LogLevel::Warn, 60000, "music: cover cache file %s is %lld bytes (> 2 MiB); evicting", path.c_str(),
              static_cast<long long>(st.st_size));
      ::unlink(path.c_str());
      // fall through to normal fetch below
    } else {
      std::string cached;
      if (readFile(path, cached)) {  // looked up before (empty file = nothing found)
        image.assign(cached.begin(), cached.end());
        return !image.empty();
      }
    }
  }
  // the network failed lately (offline, or unreachable from here): no long retries per song
  if (nowS() < retryAt) return false;
  if (online_covers_cancel::stopping()) return false;
  bool answered = true;
  const bool ok = src == Source::Deezer ? findDeezer(artist, title, image, answered)
                                            : findMusicBrainz(artist, title, image, answered);
  if (online_covers_cancel::stopping()) {
    image.clear();  // stopped mid-lookup: no partial answer, no cache/log write
    return false;
  }
  if (!ok) return false;  // offline (a pause is set) or an odd answer: not remembered
  if (image.empty() && !answered) return false;  // an odd answer: not remembered, asked again next time
  ensureDir(dir_.c_str());
  if (FILE* f = std::fopen(path.c_str(), "wb")) {
    if (!image.empty()) std::fwrite(image.data(), 1, image.size(), f);
    std::fclose(f);
  }
  logf("music: online cover for \"%s\" - \"%s\": %s", artist.c_str(), title.c_str(), image.empty() ? "none found" : "found");
  return !image.empty();
}

// Both return false when the service didn't answer (and set the pause); true otherwise, with the
// image (empty = none found); answered = false for an odd answer (not cached then).
bool OnlineCovers::findMusicBrainz(const std::string& artist, const std::string& title, std::vector<uint8_t>& image,
                                   bool& answered) {
  int status = 0;
  double now = nowS();
  auto offline = [&](const char* what) {
    {
      std::lock_guard<std::mutex> l(mu_);
      retryAt_ = now + 600;
    }
    logf("music: online covers: %s didn't answer (status %d); next try in 10 minutes", what, status);
    return false;
  };
  // the original release first (strict search); compilations etc. only if it finds nothing with a cover
  for (int strict = 1; strict >= 0 && image.empty(); --strict) {
    if (online_covers_cancel::stopping()) return false;
    now = nowS();
    double last;
    {
      std::lock_guard<std::mutex> l(mu_);
      last = lastSearch_;
    }
    if (now - last < 1.1 && !online_covers_cancel::waitSeconds(1.1 - (now - last))) return false;
    {
      std::lock_guard<std::mutex> l(mu_);
      lastSearch_ = now = nowS();
    }
    status = 0;
    const auto body = fetch_(searchUrl(artist, title, strict != 0), &status);  // (503 = MusicBrainz throttling)
    if (online_covers_cancel::stopping()) return false;
    if (body.empty()) return offline("MusicBrainz");
    for (const auto& rg : releaseGroups(std::string(body.begin(), body.end()), 3, artist)) {
      if (online_covers_cancel::stopping()) return false;
      status = 0;
      image = fetch_(coverUrl(rg), &status);
      if (online_covers_cancel::stopping()) return false;
      if (!image.empty()) break;
      if (status != 404) answered = false;  // 404 = this release group has no front cover: the next one
      if (!status) return offline("the Cover Art Archive");
    }
  }
  return true;
}

bool OnlineCovers::findDeezer(const std::string& artist, const std::string& title, std::vector<uint8_t>& image,
                              bool& answered) {
  int status = 0;
  const double now = nowS();
  auto offline = [&](const char* what) {
    {
      std::lock_guard<std::mutex> l(mu_);
      retryAt_ = now + 600;
    }
    logf("music: online covers: %s didn't answer (status %d); next try in 10 minutes", what, status);
    return false;
  };
  std::string url;
  for (int strict = 1; strict >= 0 && url.empty(); --strict) {
    if (online_covers_cancel::stopping()) return false;
    status = 0;
    const auto body = fetch_(deezerUrl(artist, title, strict != 0), &status);
    if (online_covers_cancel::stopping()) return false;
    if (body.empty()) return offline("Deezer");
    url = deezerCover(std::string(body.begin(), body.end()), artist);
    if (artist.empty()) break;  // the loose query is the same one
  }
  if (url.empty()) return true;  // none found
  if (online_covers_cancel::stopping()) return false;
  status = 0;
  image = fetch_(url, &status);
  if (online_covers_cancel::stopping()) return false;
  if (image.empty()) {
    if (!status) return offline("Deezer's image server");
    answered = false;
  }
  return true;
}

}  // namespace sr
