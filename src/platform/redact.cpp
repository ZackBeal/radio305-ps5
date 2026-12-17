// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 ZackBeal
#include "redact.hpp"

#include <cstdint>

namespace sr {

namespace {

bool isAlpha(unsigned char c) { return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z'); }
bool isDigit(unsigned char c) { return c >= '0' && c <= '9'; }
bool isSchemeChar(unsigned char c) { return isAlpha(c) || isDigit(c) || c == '+' || c == '-' || c == '.'; }
bool isHostChar(unsigned char c) {
  return isAlpha(c) || isDigit(c) || c == '-' || c == '.' || c == '_' || c == '~';
}
bool isAuthorityChar(unsigned char c) {
  // unreserved / sub-delims / userinfo / IPv6 literals, enough for the strict
  // subset we accept; anything else makes the URL unparseable.
  return isHostChar(c) || c == ':' || c == '@' || c == '[' || c == ']' || c == '%' || c == '!' || c == '$' ||
         c == '&' || c == '\'' || c == '(' || c == ')' || c == '*' || c == '+' || c == ',' || c == ';' || c == '=';
}

bool allowedHost(const std::string& host) {
  static const char* const kHosts[] = {"i.scdn.co", "api.deezer.com", "e-cdns-images.dzcdn.net",
                                       "coverartarchive.org", "musicbrainz.org"};
  for (const char* h : kHosts)
    if (host == h) return true;
  return false;
}

std::string lowerAscii(std::string s) {
  for (char& c : s)
    if (c >= 'A' && c <= 'Z') c = char(c - 'A' + 'a');
  return s;
}

std::string unknownHost(size_t len) { return "<unknown-host>/<len=" + std::to_string(len) + ">"; }

}  // namespace

std::string redactUrl(std::string_view url) {
  const size_t n = url.size();
  size_t i = 0;
  if (i >= n || !isAlpha(static_cast<unsigned char>(url[i]))) return unknownHost(n);
  while (i < n && isSchemeChar(static_cast<unsigned char>(url[i]))) ++i;
  if (i + 3 > n || url[i] != ':' || url[i + 1] != '/' || url[i + 2] != '/') return unknownHost(n);
  const std::string scheme = lowerAscii(std::string(url.substr(0, i)));
  const size_t authStart = i + 3;
  size_t authEnd = authStart;
  while (authEnd < n) {
    const char c = url[authEnd];
    if (c == '/' || c == '?' || c == '#') break;
    if (!isAuthorityChar(static_cast<unsigned char>(c))) return unknownHost(n);
    ++authEnd;
  }
  if (authEnd == authStart) return unknownHost(n);

  std::string_view authority = url.substr(authStart, authEnd - authStart);
  const size_t at = authority.rfind('@');
  if (at != std::string_view::npos) authority.remove_prefix(at + 1);  // drop userinfo
  std::string host(authority);
  if (!host.empty() && host[0] == '[') {  // IPv6 literal: keep up to ']'
    const size_t close = host.find(']');
    if (close == std::string::npos) return unknownHost(n);
    host.resize(close + 1);
  } else {
    const size_t colon = host.rfind(':');
    if (colon != std::string::npos) host.resize(colon);  // drop port
  }
  host = lowerAscii(host);
  // A single trailing dot is the FQDN form; strip it for the allowlist check.
  if (host.size() > 1 && host.back() == '.') host.pop_back();
  if (host.empty()) return unknownHost(n);

  size_t tailEnd = n;
  const size_t frag = url.find('#', authEnd);
  if (frag != std::string_view::npos) tailEnd = frag;
  const size_t tailLen = tailEnd - authEnd;

  if (!allowedHost(host)) return unknownHost(tailLen);
  return scheme + "://" + host + "/<len=" + std::to_string(tailLen) + ">";
}

const char* soloistErrName(SoloistErr err) {
  switch (err) {
    case SoloistErr::Server: return "server";
    case SoloistErr::Parse: return "parse";
    case SoloistErr::Auth: return "auth";
    case SoloistErr::Unknown: return "unknown";
  }
  return "unknown";
}

std::string redactTitle(std::string_view title, size_t max) {
  // 1. Drop control bytes except tab; keep printable ASCII and all high bytes.
  std::string s;
  s.reserve(title.size());
  for (const char ch : title) {
    const unsigned char c = static_cast<unsigned char>(ch);
    if (c == '\t' || (c >= 0x20 && c <= 0x7E) || c >= 0x80) s.push_back(ch);
  }

  // 2. Validate UTF-8; every byte that is not part of a valid sequence becomes
  // one '?' (a lone continuation byte included).
  std::string out;
  out.reserve(s.size());
  for (size_t i = 0; i < s.size();) {
    const unsigned char c = static_cast<unsigned char>(s[i]);
    if (c < 0x80) {
      out.push_back(s[i]);
      ++i;
      continue;
    }
    size_t need = 0;
    if (c >= 0xC2 && c <= 0xDF) need = 1;
    else if (c >= 0xE0 && c <= 0xEF) need = 2;
    else if (c >= 0xF0 && c <= 0xF4) need = 3;
    else {
      out.push_back('?');
      ++i;
      continue;
    }
    bool ok = i + need < s.size();
    if (ok) {
      for (size_t k = 1; k <= need; ++k) {
        const unsigned char cc = static_cast<unsigned char>(s[i + k]);
        if (cc < 0x80 || cc > 0xBF) {
          ok = false;
          break;
        }
      }
    }
    if (ok) {  // reject overlong, surrogate and out-of-range sequences
      const unsigned char c1 = static_cast<unsigned char>(s[i + 1]);
      if (need == 2 && ((c == 0xE0 && c1 < 0xA0) || (c == 0xED && c1 >= 0xA0))) ok = false;
      if (need == 3 && ((c == 0xF0 && c1 < 0x90) || (c == 0xF4 && c1 >= 0x90))) ok = false;
    }
    if (!ok) {
      out.push_back('?');
      ++i;
      continue;
    }
    out.append(s, i, need + 1);
    i += need + 1;
  }

  if (out.size() <= max) return out;

  // Cut at a codepoint boundary within out[0..cap).
  const auto cutAt = [&out](size_t cap) {
    size_t cut = 0;
    while (cut < out.size()) {
      const unsigned char c = static_cast<unsigned char>(out[cut]);
      size_t step = 1;
      if (c >= 0xC2 && c <= 0xDF) step = 2;
      else if (c >= 0xE0 && c <= 0xEF) step = 3;
      else if (c >= 0xF0 && c <= 0xF4) step = 4;
      if (cut + step > cap) break;
      cut += step;
    }
    return cut;
  };

  // The ellipsis is 3 bytes: when max cannot hold it, truncate without it so
  // the result never exceeds max.
  if (max < 3) return out.substr(0, cutAt(max));

  size_t cut = cutAt(max);
  // Drop any trailing combining mark / ZWJ cut away from its base so the
  // ellipsis is not spliced between them.
  while (cut > 0) {
    size_t start = cut;
    while (start > 0 && (static_cast<unsigned char>(out[start - 1]) & 0xC0) == 0x80) --start;
    if (start > 0) --start;  // move onto the lead byte
    const unsigned char lead = static_cast<unsigned char>(out[start]);
    const size_t span = cut - start;
    const bool combining = (lead == 0xCC || lead == 0xCD) && span == 2;
    const bool zwj = span == 3 && lead == 0xE2 && static_cast<unsigned char>(out[start + 1]) == 0x80 &&
                     static_cast<unsigned char>(out[start + 2]) == 0x8D;
    if (!combining && !zwj) break;
    cut = start;
  }
  return out.substr(0, cut) + "\xE2\x80\xA6";  // U+2026
}

}  // namespace sr
