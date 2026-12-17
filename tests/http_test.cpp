// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 ZackBeal
// net::httpGet's pieces: URLs, redirect locations, raw replies.
#include <cstdio>
#include <string>
#include <vector>

#include "net/http.hpp"

using namespace sr::net;
static int g_fail = 0;
#define CHECK(c) \
  do { if (!(c)) { std::fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); ++g_fail; } } while (0)

int main() {
  Url u;
  CHECK(parseUrl("https://coverartarchive.org/release-group/x/front-250", u) && u.https && u.port == 443 &&
        u.host == "coverartarchive.org" && u.path == "/release-group/x/front-250");
  CHECK(parseUrl("http://example.org", u) && !u.https && u.port == 80 && u.path == "/");
  CHECK(parseUrl("http://example.org:8080/a?b=c", u) && u.port == 8080 && u.host == "example.org" && u.path == "/a?b=c");
  CHECK(!parseUrl("ftp://example.org/", u) && !parseUrl("http:///x", u) && !parseUrl("http://h:99999/", u));
  // Ports are strict decimal in 1..65535: no trailing junk, no overflow.
  CHECK(!parseUrl("http://h:80abc/", u) && !parseUrl("http://h:0/", u) && !parseUrl("http://h:65536/", u) &&
        !parseUrl("http://h:99999999999999/", u) && !parseUrl("http://h:/", u));
  CHECK(parseUrl("https://h:443/x", u) && u.https && u.port == 443 && u.host == "h" && u.path == "/x");
  parseUrl("https://coverartarchive.org/release-group/x/front-250", u);
  CHECK(resolveLocation(u, "http://archive.org/download/a.jpg") == "http://archive.org/download/a.jpg");
  CHECK(resolveLocation(u, "/other") == "https://coverartarchive.org/other");
  CHECK(resolveLocation(u, "//cdn.example/x") == "https://cdn.example/x");
  int st;
  std::string loc;
  std::vector<uint8_t> body;
  auto raw = [](const std::string& s) { return std::vector<uint8_t>(s.begin(), s.end()); };
  CHECK(parseResponse(raw("HTTP/1.1 307 Temporary Redirect\r\nServer: x\r\nlocation:  http://archive.org/a\r\n\r\n"), st, loc, body) &&
        st == 307 && loc == "http://archive.org/a" && body.empty());
  CHECK(parseResponse(raw("HTTP/1.0 200 OK\r\nContent-Type: image/jpeg\r\n\r\nJPEG\r\n\r\nX"), st, loc, body) && st == 200 &&
        loc.empty() && std::string(body.begin(), body.end()) == "JPEG\r\n\r\nX");
  CHECK(!parseResponse(raw("garbage"), st, loc, body) && !parseResponse(raw("HTTP/1.1 200 OK\r\nno end"), st, loc, body));
  std::printf("%s (%d failure(s))\n", g_fail ? "FAILED" : "ok", g_fail);
  return g_fail ? 1 : 0;
}
