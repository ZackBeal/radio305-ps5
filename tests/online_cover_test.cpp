// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 ZackBeal
// OnlineCovers with a fake fetch: the MusicBrainz search URL, release groups from its answer
// (confident matches only, official albums first, each once), the Cover Art Archive URL, 404 =
// the next release group, the cache (a hit, a miss remembered), offline = not cached and a pause.
#include <unistd.h>

#include <cstdio>
#include <cstdlib>
#include <map>
#include <string>
#include <utility>
#include <vector>

#include "art/online_cover.hpp"

using namespace sr;
static int g_fail = 0;
#define CHECK(c) \
  do { if (!(c)) { std::fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); ++g_fail; } } while (0)

static const char* RG1 = "11111111-1111-1111-1111-111111111111";  // a compilation, official
static const char* RG2 = "22222222-2222-2222-2222-222222222222";  // the album, official
static const char* RG3 = "33333333-3333-3333-3333-333333333333";  // low score: another song

namespace {
std::string rel(const char* rg, const char* status, const char* type, const char* sec, const char* date, const char* ac) {
  std::string r = std::string(R"({"status":")") + status + R"(","date":")" + date + R"(","release-group":{"id":")" + rg +
                  R"(","primary-type":")" + type + R"(","secondary-types":[)" + sec + "]}";
  if (*ac) r += std::string(R"(,"artist-credit":[{"name":")") + ac + R"("}])";
  return r + "}";
}
std::string rec(int score, const char* artist, const std::string& releases) {
  return "{\"score\":" + std::to_string(score) + R"(,"artist-credit":[{"name":")" + artist + R"("}],"releases":[)" + releases + "]}";
}
}  // namespace

int main() {
  CHECK(OnlineCovers::searchUrl("ABBA", "Dancing \"Queen\"", false) ==
        "https://musicbrainz.org/ws/2/recording/?fmt=json&limit=25&query=recording%3A%22Dancing%20%5C%22Queen%5C%22%22%20AND%20artist%3A%22ABBA%22");
  CHECK(OnlineCovers::searchUrl("", "Song", false) == "https://musicbrainz.org/ws/2/recording/?fmt=json&limit=25&query=recording%3A%22Song%22");
  CHECK(OnlineCovers::searchUrl("A", "S", true).find("NOT%20secondarytype%3Acompilation") != std::string::npos);
  CHECK(OnlineCovers::coverUrl(RG2) == std::string("https://coverartarchive.org/release-group/") + RG2 + "/front-250");
  // as MusicBrainz answered for "Dancing Queen" (live, 2026-12-10), shortened: a Various Artists
  // compilation first, ABBA's own compilation, a remix album, a cover version, the original album
  const std::string mb = std::string(R"({"recordings":[)") +
      rec(100, "ABBA", rel(RG1, "Official", "Album", "\"Compilation\"", "2023-12-01", "Various Artists")) + "," +
      rec(100, "ABBA", rel("55555555-5555-5555-5555-555555555555", "Official", "Album", "\"Compilation\"", "1992", "ABBA")) + "," +
      rec(100, "ABBA", rel("66666666-6666-6666-6666-666666666666", "Official", "Album", "\"Remix\"", "2008", "ABBA")) + "," +
      rec(95, "ABBA-esque", rel(RG3, "Official", "Album", "", "1999-08-09", "ABBA-esque")) + "," +
      rec(100, "ABBA", rel(RG2, "Official", "Album", "", "2006-10-16", "") + "," +
                           rel("77777777-7777-7777-7777-777777777777", "Official", "Single", "", "1976-08-16", "")) + "," +
      rec(40, "ABBA", rel("88888888-8888-8888-8888-888888888888", "Official", "Album", "", "1970", "")) + "]}";
  const auto rgs = OnlineCovers::releaseGroups(mb, 4, "ABBA");
  CHECK(rgs.size() == 4 && rgs[0] == RG2 && rgs[1] == "77777777-7777-7777-7777-777777777777" &&
        rgs[2] == "66666666-6666-6666-6666-666666666666" && rgs[3] == "55555555-5555-5555-5555-555555555555");
  CHECK(OnlineCovers::releaseGroups(mb, 9, "ABBA").back() == RG1);  // Various Artists: last; the cover version: never
  CHECK(OnlineCovers::releaseGroups("not json", 3, "A").empty());
  CHECK(OnlineCovers::releaseGroups(R"({"recordings":[]})", 3, "A").empty());
  CHECK(OnlineCovers::cacheName("ABBA", "Dancing Queen") == OnlineCovers::cacheName("abba", "DANCING QUEEN"));

  const std::string dir = "online_cover_test_cache";
  std::system(("rm -rf " + dir).c_str());
  std::map<std::string, std::pair<int, std::string>> web;  // url -> status, body
  std::vector<std::string> asked;
  bool online = true;
  auto fetch = [&](const std::string& u, int* status) -> std::vector<uint8_t> {
    asked.push_back(u);
    *status = 0;
    if (!online) return {};
    auto it = web.find(u);
    const auto r = it == web.end() ? std::make_pair(404, std::string()) : it->second;
    *status = r.first;
    return r.first == 200 ? std::vector<uint8_t>(r.second.begin(), r.second.end()) : std::vector<uint8_t>{};
  };
  OnlineCovers oc(fetch, dir, OnlineCovers::Source::MusicBrainz);
  std::vector<uint8_t> img;
  const std::string none = R"({"recordings":[]})";
  // strict search: the original album has no cover (404), the single has one
  web[OnlineCovers::searchUrl("ABBA", "Dancing Queen", true)] = {200, mb};
  web[OnlineCovers::coverUrl("77777777-7777-7777-7777-777777777777")] = {200, "JPEGDATA"};
  CHECK(oc.find("ABBA", "Dancing Queen", img) && std::string(img.begin(), img.end()) == "JPEGDATA" && asked.size() == 3);
  CHECK(asked[1] == OnlineCovers::coverUrl(RG2));
  CHECK(oc.find("ABBA", "Dancing Queen", img) && asked.size() == 3);  // cached
  // strict finds nothing: the broad search
  web[OnlineCovers::searchUrl("Some", "Song", true)] = {200, none};
  web[OnlineCovers::searchUrl("Some", "Song", false)] = {200, std::string(R"({"recordings":[)") +
      rec(100, "Some", rel(RG1, "Official", "Album", "\"Compilation\"", "2001", "Various Artists")) + "]}"};
  web[OnlineCovers::coverUrl(RG1)] = {200, "COMP"};
  CHECK(oc.find("Some", "Song", img) && std::string(img.begin(), img.end()) == "COMP");
  // nothing found anywhere: remembered, asked once (two searches)
  web[OnlineCovers::searchUrl("Nobody", "Nothing", true)] = {200, none};
  web[OnlineCovers::searchUrl("Nobody", "Nothing", false)] = {200, none};
  size_t n0 = asked.size();
  CHECK(!oc.find("Nobody", "Nothing", img) && asked.size() == n0 + 2);
  CHECK(!oc.find("Nobody", "Nothing", img) && asked.size() == n0 + 2);
  // offline: not cached, then a pause; a later run asks again
  online = false;
  n0 = asked.size();
  CHECK(!oc.find("Later", "Song", img) && asked.size() == n0 + 1);
  online = true;
  CHECK(!oc.find("Later", "Song", img) && asked.size() == n0 + 1);
  {
    OnlineCovers fresh(fetch, dir, OnlineCovers::Source::MusicBrainz);
    web[OnlineCovers::searchUrl("Later", "Song", true)] = {200, none};
    web[OnlineCovers::searchUrl("Later", "Song", false)] = {200, none};
    CHECK(!fresh.find("Later", "Song", img) && asked.size() == n0 + 3);
  }
  // Deezer: the first hit by the same artist (a cover version by another artist is skipped)
  CHECK(OnlineCovers::deezerUrl("ABBA", "Dancing Queen", true) ==
        "https://api.deezer.com/search?limit=10&q=artist%3A%22ABBA%22%20track%3A%22Dancing%20Queen%22");
  const std::string dz =
      R"({"data":[{"title":"Dancing Queen","artist":{"name":"ABBA-esque"},"album":{"title":"Party","cover_medium":"https:\/\/cdn-images.dzcdn.net\/images\/cover\/aaa\/250x250-000000-80-0-0.jpg"}},)"
      R"({"title":"Dancing Queen","artist":{"name":"ABBA"},"album":{"title":"ABBA Gold","cover_medium":"http:\/\/cdn-images.dzcdn.net\/images\/cover\/bbb\/250x250-000000-80-0-0.jpg"}}],"total":2})";
  CHECK(OnlineCovers::deezerCover(dz, "ABBA") == "https://cdn-images.dzcdn.net/images/cover/bbb/250x250-000000-80-0-0.jpg");
  CHECK(OnlineCovers::deezerCover(dz, "").find("/aaa/") != std::string::npos);
  CHECK(OnlineCovers::deezerCover(R"({"data":[{"artist":{"name":"ABBA"},"album":{"cover_medium":"http:\/\/evil.example\/x.jpg"}}]})", "ABBA").empty());
  CHECK(OnlineCovers::cacheName("A", "T", OnlineCovers::Source::Deezer) != OnlineCovers::cacheName("A", "T", OnlineCovers::Source::MusicBrainz));
  {
    OnlineCovers d(fetch, dir);  // Deezer
    web[OnlineCovers::deezerUrl("ABBA", "Dancing Queen", true)] = {200, dz};
    web["https://cdn-images.dzcdn.net/images/cover/bbb/250x250-000000-80-0-0.jpg"] = {200, "GOLD"};
    const size_t n = asked.size();
    CHECK(d.find("ABBA", "Dancing Queen", img) && std::string(img.begin(), img.end()) == "GOLD" && asked.size() == n + 2);
    CHECK(d.find("ABBA", "Dancing Queen", img) && asked.size() == n + 2);  // cached
    web[OnlineCovers::deezerUrl("X", "Y", true)] = {200, R"({"data":[],"total":0})"};
    web[OnlineCovers::deezerUrl("X", "Y", false)] = {200, R"({"data":[],"total":0})"};
    CHECK(!d.find("X", "Y", img) && asked.size() == n + 4);  // strict, then loose; remembered
    CHECK(!d.find("X", "Y", img) && asked.size() == n + 4);
  }
  // setSource/source: the source is changeable live, and find() follows it (its own cache
  // namespace and service), without rebuilding the OnlineCovers.
  {
    OnlineCovers sw(fetch, dir);  // Deezer by default
    CHECK(sw.source() == OnlineCovers::Source::Deezer);
    sw.setSource(OnlineCovers::Source::MusicBrainz);
    CHECK(sw.source() == OnlineCovers::Source::MusicBrainz);
    web[OnlineCovers::searchUrl("Switch", "Song", true)] = {200, none};
    web[OnlineCovers::searchUrl("Switch", "Song", false)] = {200, none};
    size_t n = asked.size();
    CHECK(!sw.find("Switch", "Song", img) && asked.size() == n + 2);  // MusicBrainz: strict, then loose
    CHECK(asked[n].find("musicbrainz.org") != std::string::npos);
    sw.setSource(OnlineCovers::Source::Deezer);
    CHECK(sw.source() == OnlineCovers::Source::Deezer);
    web[OnlineCovers::deezerUrl("Switch", "Song", true)] = {200, R"({"data":[],"total":0})"};
    web[OnlineCovers::deezerUrl("Switch", "Song", false)] = {200, R"({"data":[],"total":0})"};
    n = asked.size();
    CHECK(!sw.find("Switch", "Song", img) && asked.size() == n + 2);  // Deezer again (a different cache name)
    CHECK(asked[n].find("api.deezer.com") != std::string::npos);
    CHECK(!sw.find("Switch", "Song", img) && asked.size() == n + 2);  // cached
    // Switching source after an offline failure clears the retry pause: the
    // new source is tried at once instead of waiting out the old one's pause.
    online = false;
    n = asked.size();
    CHECK(!sw.find("Retry", "Song", img) && asked.size() == n + 1);  // Deezer offline: one try, then paused
    online = true;
    web[OnlineCovers::searchUrl("Retry", "Song", true)] = {200, none};
    web[OnlineCovers::searchUrl("Retry", "Song", false)] = {200, none};
    sw.setSource(OnlineCovers::Source::MusicBrainz);
    CHECK(sw.source() == OnlineCovers::Source::MusicBrainz);
    CHECK(!sw.find("Retry", "Song", img) && asked.size() == n + 3);  // retried at once: strict, then loose
    CHECK(asked[n + 1].find("musicbrainz.org") != std::string::npos);
    CHECK(!sw.find("Retry", "Song", img) && asked.size() == n + 3);  // the MusicBrainz miss is cached
    // Re-setting the same source keeps the pause; switching away clears it again.
    online = false;
    CHECK(!sw.find("Retry2", "Song", img) && asked.size() == n + 4);  // MusicBrainz offline
    online = true;
    sw.setSource(OnlineCovers::Source::MusicBrainz);
    CHECK(sw.source() == OnlineCovers::Source::MusicBrainz);
    CHECK(!sw.find("Retry2", "Song", img) && asked.size() == n + 4);  // still paused: not asked
    web[OnlineCovers::deezerUrl("Retry2", "Song", true)] = {200, R"({"data":[],"total":0})"};
    web[OnlineCovers::deezerUrl("Retry2", "Song", false)] = {200, R"({"data":[],"total":0})"};
    sw.setSource(OnlineCovers::Source::Deezer);
    CHECK(sw.source() == OnlineCovers::Source::Deezer);
    CHECK(!sw.find("Retry2", "Song", img) && asked.size() == n + 6);  // Deezer tried at once: strict, then loose
  }
  // Source::None: find() returns false at once, before cache or network, even though the fake
  // fetcher (and the Deezer cache for ABBA) would succeed; switching live works both ways.
  {
    CHECK(static_cast<int>(OnlineCovers::Source::None) == 0);
    CHECK(static_cast<int>(OnlineCovers::Source::Deezer) == 1);
    CHECK(static_cast<int>(OnlineCovers::Source::MusicBrainz) == 2);
    CHECK(std::string(OnlineCovers::sourceName(OnlineCovers::Source::None)) == "none");
    CHECK(std::string(OnlineCovers::sourceName(OnlineCovers::Source::Deezer)) == "deezer");
    CHECK(std::string(OnlineCovers::sourceName(OnlineCovers::Source::MusicBrainz)) == "musicbrainz");
    CHECK(OnlineCovers::cacheName("A", "T", OnlineCovers::Source::None) !=
          OnlineCovers::cacheName("A", "T", OnlineCovers::Source::Deezer));
    CHECK(OnlineCovers::cacheName("A", "T", OnlineCovers::Source::None) !=
          OnlineCovers::cacheName("A", "T", OnlineCovers::Source::MusicBrainz));
    OnlineCovers off(fetch, dir, OnlineCovers::Source::None);
    CHECK(off.source() == OnlineCovers::Source::None);
    size_t n = asked.size();
    CHECK(!off.find("ABBA", "Dancing Queen", img) && img.empty() && asked.size() == n);
    const std::string dz2 =
        R"({"data":[{"artist":{"name":"NoneTest"},"album":{"cover_medium":"https:\/\/cdn-images.dzcdn.net\/images\/cover\/ccc\/250x250-000000-80-0-0.jpg"}}]})";
    web[OnlineCovers::deezerUrl("NoneTest", "Song", true)] = {200, dz2};
    web["https://cdn-images.dzcdn.net/images/cover/ccc/250x250-000000-80-0-0.jpg"] = {200, "ON"};
    off.setSource(OnlineCovers::Source::Deezer);
    CHECK(off.source() == OnlineCovers::Source::Deezer);
    n = asked.size();
    CHECK(off.find("NoneTest", "Song", img) && std::string(img.begin(), img.end()) == "ON" && asked.size() == n + 2);
    off.setSource(OnlineCovers::Source::None);
    CHECK(off.source() == OnlineCovers::Source::None);
    n = asked.size();
    CHECK(!off.find("NoneTest", "Song", img) && img.empty() && asked.size() == n);  // cached, but None wins
    web[OnlineCovers::searchUrl("NoneTest", "Song", true)] = {200, none};
    web[OnlineCovers::searchUrl("NoneTest", "Song", false)] = {200, none};
    off.setSource(OnlineCovers::Source::MusicBrainz);
    CHECK(off.source() == OnlineCovers::Source::MusicBrainz);
    n = asked.size();
    CHECK(!off.find("NoneTest", "Song", img) && asked.size() == n + 2);  // MusicBrainz: strict, then loose
    CHECK(asked[n].find("musicbrainz.org") != std::string::npos);
    off.setSource(OnlineCovers::Source::None);
    CHECK(off.source() == OnlineCovers::Source::None);
    n = asked.size();
    CHECK(!off.find("NoneTest", "Song", img) && img.empty() && asked.size() == n);
  }
  // An oversized cache file (a tampered or corrupted entry) is evicted and treated as a miss.
  {
    char tmpl[] = "online_cover_test_big_XXXXXX";
    char* td = mkdtemp(tmpl);
    CHECK(td != nullptr);
    if (td) {
      online = true;
      const std::string bpath = std::string(td) + "/" + OnlineCovers::cacheName("ABBA", "Big Cache", OnlineCovers::Source::Deezer);
      if (FILE* f = std::fopen(bpath.c_str(), "wb")) {
        const std::vector<char> chunk(1u << 20, 'x');  // 3 MiB
        for (int i = 0; i < 3; ++i) std::fwrite(chunk.data(), 1, chunk.size(), f);
        std::fclose(f);
      }
      CHECK(::access(bpath.c_str(), F_OK) == 0);
      const std::string bigUrl = "https://cdn-images.dzcdn.net/images/cover/big/250x250-000000-80-0-0.jpg";
      const std::string bigDz =
          R"({"data":[{"artist":{"name":"ABBA"},"album":{"cover_medium":"https:\/\/cdn-images.dzcdn.net\/images\/cover\/big\/250x250-000000-80-0-0.jpg"}}]})";
      web[OnlineCovers::deezerUrl("ABBA", "Big Cache", true)] = {200, bigDz};
      web[bigUrl] = {500, ""};  // an odd answer: fetched, but not cached
      OnlineCovers big(fetch, td);  // Deezer
      size_t n = asked.size();
      CHECK(!big.find("ABBA", "Big Cache", img));
      CHECK(::access(bpath.c_str(), F_OK) != 0);  // the oversized entry was unlinked
      CHECK(asked.size() == n + 2);               // cache miss: search + image fetched
      CHECK(img.empty());
      web[bigUrl] = {200, "BIGPNG"};
      n = asked.size();
      CHECK(big.find("ABBA", "Big Cache", img));
      CHECK(asked.size() == n + 2);
      CHECK(std::string(img.begin(), img.end()) == "BIGPNG");
      std::system(("rm -rf " + std::string(td)).c_str());
    }
  }
  std::system(("rm -rf " + dir).c_str());
  std::printf("%s (%d failure(s))\n", g_fail ? "FAILED" : "ok", g_fail);
  return g_fail ? 1 : 0;
}
