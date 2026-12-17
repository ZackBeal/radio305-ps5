// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 ZackBeal
// Field-level redaction (L5-11): URL allowlist, Soloist error class names,
// UTF-8-safe title cleanup and truncation.
#undef NDEBUG
#include <cassert>

#include <cstdio>
#include <string>

#include "platform/redact.hpp"

using namespace sr;

int main() {
  // Allowlisted host: scheme and host survive, path/query only as a length.
  {
    const std::string out = redactUrl("https://i.scdn.co/image/abc?token=SECRET");
    assert(out == "https://i.scdn.co/<len=23>");
    assert(out.find("SECRET") == std::string::npos);
  }
  {
    const std::string out = redactUrl("https://api.deezer.com:443/track/1?q=a#frag");
    assert(out == "https://api.deezer.com/<len=12>");
  }
  {
    const std::string out = redactUrl("https://e-cdns-images.dzcdn.net/images/cover/x.jpg");
    assert(out.rfind("https://e-cdns-images.dzcdn.net/<len=", 0) == 0);
  }
  {
    const std::string out = redactUrl("http://coverartarchive.org/release/1");
    assert(out.rfind("http://coverartarchive.org/<len=", 0) == 0);
  }
  {
    const std::string out = redactUrl("https://musicbrainz.org/ws/2/release?fmt=json");
    assert(out.rfind("https://musicbrainz.org/<len=", 0) == 0);
  }
  // Allowlist match is case-insensitive; a single trailing dot (FQDN) is stripped.
  {
    const std::string out = redactUrl("https://I.SCDN.CO/image/abc");
    assert(out == "https://i.scdn.co/<len=10>");
  }
  {
    const std::string out = redactUrl("https://musicbrainz.org./path");
    assert(out == "https://musicbrainz.org/<len=5>");
  }

  // Disallowed host: only the placeholder and tail length remain.
  {
    const std::string out = redactUrl("https://evil.example.com/abc?x=1");
    assert(out == "<unknown-host>/<len=8>");
    assert(out.find("evil") == std::string::npos);
  }

  // bearer-token URLs: neither userinfo nor query token leaks.
  {
    const std::string out = redactUrl("https://Bearer:tok123@i.scdn.co/path?token=tok456");
    assert(out.rfind("https://i.scdn.co/<len=", 0) == 0);
    assert(out.find("tok123") == std::string::npos);
    assert(out.find("tok456") == std::string::npos);
    assert(out.find("Bearer") == std::string::npos);
  }
  {
    const std::string out = redactUrl("Bearer abc.def.ghi");
    assert(out.rfind("<unknown-host>/<len=", 0) == 0);
    assert(out.find("abc") == std::string::npos);
  }

  // Title: CR/LF and other controls stripped, tab kept.
  assert(redactTitle("a\r\nb") == "ab");
  assert(redactTitle("a\x01" "b\x7F" "c") == "abc");
  assert(redactTitle("a\tb") == "a\tb");

  // Invalid UTF-8 bytes become '?'.
  assert(redactTitle(std::string("ok\x80\xFF", 4)) == "ok??");
  assert(redactTitle(std::string("\xC3(", 2)) == "?(");
  assert(redactTitle("caf\xC3\xA9") == "caf\xC3\xA9");

  // Truncation: 100 chars cut to max + U+2026.
  {
    const std::string in(100, 'a');
    const std::string out = redactTitle(in, 40);
    assert(out == std::string(40, 'a') + "\xE2\x80\xA6");
    assert(out.size() == 43);
  }
  // Multibyte truncation never splits a codepoint.
  {
    std::string in;
    for (int i = 0; i < 20; ++i) in += "\xC3\xA9";  // 20 x 2 bytes
    const std::string out = redactTitle(in, 39);
    std::string expect;
    for (int i = 0; i < 19; ++i) expect += "\xC3\xA9";
    assert(out == expect + "\xE2\x80\xA6");
    assert(out.size() == 38 + 3);
  }
  assert(redactTitle("short") == "short");

  // max < 3: truncate without an ellipsis so the output never exceeds max.
  assert(redactTitle("abcdef", 0).empty());
  assert(redactTitle("abcdef", 2) == "ab");
  assert(redactTitle("abcdef", 1) == "a");
  // A trailing combining mark is dropped before the ellipsis is appended.
  {
    const std::string out = redactTitle("a\xCC\x81" "bcde", 3);  // a + U+0301
    assert(out == std::string("a") + "\xE2\x80\xA6");
  }

  // SoloistErr names round-trip the enum.
  assert(std::string(soloistErrName(SoloistErr::Server)) == "server");
  assert(std::string(soloistErrName(SoloistErr::Parse)) == "parse");
  assert(std::string(soloistErrName(SoloistErr::Auth)) == "auth");
  assert(std::string(soloistErrName(SoloistErr::Unknown)) == "unknown");

  std::printf("redact_test: ok\n");
  return 0;
}
