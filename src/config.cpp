// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 ZackBeal
#include "config.hpp"

#include <arpa/inet.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <fcntl.h>
#include <unistd.h>
#include <atomic>
#include <cctype>
#include <cerrno>
#include <climits>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <sstream>

#include "game/game_memory.hpp"
#include "platform/atomic_file.hpp"
#include "platform/platform.hpp"

namespace sr {

namespace {
std::string trim(const std::string& s) {
  const auto b = s.find_first_not_of(" \t\r\n");
  if (b == std::string::npos) return "";
  const auto e = s.find_last_not_of(" \t\r\n");
  return s.substr(b, e - b + 1);
}

// Keys accepted by Config::set() (kept in sync with its branches below).
bool isKnownConfigKey(const std::string& key) {
  static const char* const keys[] = {
      "source", "sink", "wav", "title", "artist", "cover", "volume", "boost_db", "net_port", "net_bind",
      "soloist_ws", "dns", "music", "spotify", "title_id", "sigs", "sigs_unchecked", "wheel_hint", "wheel_icon",
      "online_covers", "ca_bundle", "cover_source", "live_label", "song_line", "settings_menu", "health_tracks",
      "log_level", "radio_station",
      "dlna", "dlna_port", "dlna_name", "dlna_bind", "airplay", "airplay_port", "airplay_name", "airplay_bind",
      "airplay_boost_db", "radio_dir", "spotify_folder", "local_name", "music_boost_db"};
  for (const char* k : keys)
    if (key == k) return true;
  return false;
}

bool isBoolStr(const std::string& v) { return v == "0" || v == "1"; }

bool parseIntClamped(const std::string& key, const std::string& raw, int& out) {
  const std::string v = trim(raw);
  char* end = nullptr;
  errno = 0;
  const long n = v.empty() ? 0 : std::strtol(v.c_str(), &end, 10);
  if (v.empty() || end == v.c_str() || !end || *end != '\0') {
    logf("config: bad int for %s='%s', keeping current", key.c_str(), raw.c_str());
    return false;
  }
  out = n < INT_MIN ? INT_MIN : n > INT_MAX ? INT_MAX : int(n);
  return true;
}

// Strict whole-string float parse (mirrors parseIntClamped): trailing junk,
// empty input, NaN/Inf and ERANGE are rejected and keep the current value.
// Config::clamp() still enforces the [-24..18] range afterwards.
bool parseFloatClamped(const std::string& key, const std::string& raw, float& out) {
  const std::string v = trim(raw);
  char* end = nullptr;
  errno = 0;
  const float f = v.empty() ? 0.0f : std::strtof(v.c_str(), &end);
  if (v.empty() || end == v.c_str() || !end || *end != '\0' || !std::isfinite(f) || errno == ERANGE) {
    logf("config: bad float for %s='%s', keeping current", key.c_str(), raw.c_str());
    return false;
  }
  out = f;
  return true;
}

void parseBool(bool& dst, const std::string& key, const std::string& v) {
  if (isBoolStr(v)) dst = v == "1";
  else logf("config: bad bool for %s='%s', keeping default %d", key.c_str(), v.c_str(), dst ? 1 : 0);
}

bool checkConfigRange(const std::string& key, const std::string& value, std::string& msg) {
  const std::string v = trim(value);
  const auto out = [&](const char* range) {
    msg = "config: value " + value + " for " + key + " out of range " + range;
    return false;
  };
  char* end = nullptr;
  errno = 0;
  if (key == "volume" || key == "net_port" || key == "dlna_port" || key == "airplay_port") {
    const long lo = key == "volume" ? 0 : 1, hi = key == "volume" ? 100 : 65535;
    const long n = std::strtol(v.c_str(), &end, 10);
    const bool numeric = !v.empty() && end != v.c_str() && end && *end == '\0';
    if (numeric && (errno == ERANGE || n < lo || n > hi)) return out(key == "volume" ? "[0..100]" : "[1..65535]");
  } else if (key == "boost_db" || key == "music_boost_db" || key == "airplay_boost_db") {
    const float f = std::strtof(v.c_str(), &end);
    const bool numeric = !v.empty() && end != v.c_str() && end && *end == '\0' && std::isfinite(f);
    if (numeric && (errno == ERANGE || f < -24.0f || f > 18.0f)) return out("[-24..18]");
  }
  return true;
}

// Whole-string numeric checks for the keys updateConfigFile may write, so a
// non-numeric update is refused cleanly instead of being written for
// Config::load to atoi/atof into a silent 0.
bool isIntValue(const std::string& raw) {
  const std::string v = trim(raw);
  if (v.empty()) return false;
  char* end = nullptr;
  errno = 0;
  std::strtol(v.c_str(), &end, 10);
  return end != v.c_str() && end && *end == '\0' && errno != ERANGE;
}

bool isFloatValue(const std::string& raw) {
  const std::string v = trim(raw);
  if (v.empty()) return false;
  char* end = nullptr;
  errno = 0;
  const float f = std::strtof(v.c_str(), &end);
  return end != v.c_str() && end && *end == '\0' && errno != ERANGE && std::isfinite(f);
}

bool isValidConfigValue(const std::string& key, const std::string& value) {
  if (key == "volume") {
    if (!isIntValue(value)) return false;
    const std::string v = trim(value);
    char* end = nullptr;
    errno = 0;
    const long n = std::strtol(v.c_str(), &end, 10);
    return end != v.c_str() && end && *end == '\0' && errno != ERANGE && n >= 0 && n <= 100;
  }
  if (key == "net_port" || key == "dlna_port" || key == "airplay_port") return isIntValue(value);
  if (key == "boost_db" || key == "music_boost_db" || key == "airplay_boost_db") return isFloatValue(value);
  if (key == "cover_source") {
    const std::string v = trim(value);
    return v == "deezer" || v == "musicbrainz";
  }
  if (key == "live_label") {
    const std::string v = trim(value);
    return v == "0" || v == "1" || v == "watch";
  }
  if (key == "wheel_hint") {
    HintMode m = HintMode::Auto;
    return parseHintMode(value, m);
  }
  if (key == "log_level") {
    const std::string v = trim(value);
    return v == "err" || v == "warn" || v == "info" || v == "debug";
  }
  if (key == "wheel_icon" || key == "settings_menu" || key == "health_tracks" ||
      key == "spotify" || key == "airplay" || key == "dlna" || key == "online_covers" || key == "song_line" ||
      key == "sigs_unchecked" || key == "music") {
    return isBoolStr(value);
  }
  return true;
}
}  // namespace

bool Config::set(const std::string& key, const std::string& v) {
  if (key == "source") source = v;
  else if (key == "sink") sink = v;
  else if (key == "wav") wav = v;
  else if (key == "title") title = v;
  else if (key == "artist") artist = v;
  else if (key == "cover") cover = v;
  else if (key == "volume") {
    int n = 0;
    if (parseIntClamped(key, v, n)) volume = n;
  }
  else if (key == "boost_db") { float f = boostDb; if (parseFloatClamped(key, v, f)) boostDb = f; }
  else if (key == "net_port") {
    int n = 0;
    if (parseIntClamped(key, v, n)) netPort = n;
  }
  else if (key == "net_bind") netBind = v;
  else if (key == "soloist_ws") soloistWs = v;
  else if (key == "dns") dns = v;
  else if (key == "music") parseBool(music, key, v);
  else if (key == "spotify") parseBool(spotify, key, v);
  else if (key == "title_id") {
    const std::string t = trim(v);
    std::string lower = t;
    for (char& ch : lower) ch = char(std::tolower(static_cast<unsigned char>(ch)));
    if (t.empty() || lower == "auto") {
      titleId.clear();
    } else if (!isValidTitleIdFormat(t)) {
      logWarn("config: ignoring invalid title_id='%s' (expected 4 uppercase letters + 5 digits, e.g. PPSA38500)",
              v.c_str());
    } else {
      titleId = t;
      if (!isKnownGta6TitleId(t))
        logWarn("config: title_id=%s is outside the known GTA VI Title ID list; live vtable checks still apply",
                t.c_str());
    }
  }
  else if (key == "sigs") sigs = v;
  else if (key == "sigs_unchecked") parseBool(sigsUnchecked, key, v);
  else if (key == "wheel_hint") {
    HintMode m = wheelHint;
    if (parseHintMode(v, m)) wheelHint = m;
    else logf("config: ignoring invalid wheel_hint=%s (use off, minimal, auto, always, 0, or 1)", v.c_str());
  }
  else if (key == "wheel_icon") parseBool(wheelIcon, key, v);
  else if (key == "online_covers") parseBool(onlineCovers, key, v);
  else if (key == "ca_bundle") caBundle = v;
  else if (key == "cover_source") coverSource = v == "musicbrainz" ? v : "deezer";
  else if (key == "live_label") liveLabel = v == "0" ? 0 : v == "watch" ? 1 : 2;
  else if (key == "song_line") parseBool(songLine, key, v);
  else if (key == "settings_menu") parseBool(settingsMenu, key, v);
  else if (key == "health_tracks") parseBool(healthTracks, key, v);
  else if (key == "log_level") {
    const std::string lv = trim(v);
    if (lv == "err" || lv == "warn" || lv == "info" || lv == "debug") logLevel = lv;
    else logWarn("config: bad log_level '%s' (err|warn|info|debug), keeping %s", v.c_str(), logLevel.c_str());
  }
  else if (key == "radio_station") {
    if (v.empty() || v == "thrillbilly") radioStation = 0xFD094486u;
    else if (v == "vault") radioStation = 0x914C61B6u;
    else {
      const std::string s = trim(v);
      char* end = nullptr;
      errno = 0;
      unsigned long long h = 0;
      bool bad = s.empty() || s[0] == '-';
      if (!bad) {
        h = std::strtoull(s.c_str(), &end, 16);
        if (end == s.c_str() || !end || *end != '\0' || errno == ERANGE || h > 0xFFFFFFFFull) bad = true;
      }
      if (bad) {
        logf("config: radio_station=%s: not thrillbilly, vault or a hex hash; using thrillbilly", v.c_str());
        radioStation = 0xFD094486u;
      } else {
        radioStation = uint32_t(h);
      }
    }
  }
  else if (key == "dlna") parseBool(dlna, key, v);
  else if (key == "dlna_port") {
    int n = 0;
    if (parseIntClamped(key, v, n)) dlnaPort = n;
  }
  else if (key == "dlna_name") dlnaName = v;
  else if (key == "dlna_bind") dlnaBind = v;
  else if (key == "airplay") parseBool(airplay, key, v);
  else if (key == "airplay_port") {
    // Keep 0 for clamp() to turn into the default port; clamp the rest
    // before the narrowing cast so negatives do not wrap around.
    int p = 0;
    if (parseIntClamped(key, v, p))
      airplayPort = static_cast<uint16_t>(p < 0 ? 1 : p > 65535 ? 65535 : p);
  } else if (key == "airplay_name") airplayName = trim(v);
  else if (key == "airplay_bind") airplayBind = v;
  else if (key == "airplay_boost_db") { float f = airplayBoostDb; if (parseFloatClamped(key, v, f)) airplayBoostDb = f; }
  else if (key == "radio_dir") radioDir = v;
  else if (key == "spotify_folder") spotifyFolder = v;
  else if (key == "local_name") localName = v;
  else if (key == "music_boost_db") { float f = musicBoostDb; if (parseFloatClamped(key, v, f)) musicBoostDb = f; }
  else return false;
  return true;
}

Config Config::load(int argc, char** argv) {
  Config c;
  std::string text;
  const std::string path = std::string(kDataDir) + "/config.txt";
  if (readFile(path, text)) {
    std::istringstream in(text);
    std::string line;
    while (std::getline(in, line)) {
      line = trim(line);
      if (line.empty() || line[0] == '#') continue;
      const auto eq = line.find('=');
      if (eq == std::string::npos) continue;
      const std::string k = trim(line.substr(0, eq)), v = trim(line.substr(eq + 1));
      if (!c.set(k, v)) logf("config: unknown key '%s' (ignored)", k.c_str());
    }
    logf("config: read %s", path.c_str());
  }
  for (int i = 1; i < argc;) {
    const std::string k = argv[i];
    if (k.rfind("--", 0) == 0 && i + 1 < argc) {
      if (c.set(k.substr(2), argv[i + 1])) {
        i += 2;
        continue;
      }
      logf("args: ignoring '%s'", argv[i]);
      i += 2;
      continue;
    }
    if (k.rfind("--", 0) == 0) {
      logf("args: ignoring '%s'", argv[i]);
    } else {
      logf("config: ignoring stray arg '%s'", argv[i]);
    }
    ++i;
  }
  c.clamp();
  return c;
}

void Config::clamp() {
  auto fit = [](auto& v, auto lo, auto hi, const char* key) {
    if (!(v >= lo && v <= hi)) {  // (also catches a NaN from atof("nan"))
      const auto was = v;
      v = v > hi ? hi : lo;
      logf("config: %s=%g is out of range (%g..%g): using %g", key, double(was), double(lo), double(hi), double(v));
    }
  };
  fit(volume, 0, 100, "volume");
  fit(boostDb, -24.0f, 18.0f, "boost_db");
  fit(musicBoostDb, -24.0f, 18.0f, "music_boost_db");
  fit(airplayBoostDb, -24.0f, 18.0f, "airplay_boost_db");
  fit(netPort, 1, 65535, "net_port");
  fit(dlnaPort, 1, 65535, "dlna_port");
  if (airplayPort == 0) airplayPort = 9206;  // empty or non-numeric via atoi: use the default
  fit(airplayPort, 1, 65535, "airplay_port");
  if (logLevel != "err" && logLevel != "warn" && logLevel != "info" && logLevel != "debug") {
    logWarn("config: log_level='%s' is not err|warn|info|debug: using info", logLevel.c_str());
    logLevel = "info";
  }
  const LogLevel mapped = logLevel == "err"    ? LogLevel::Err
                          : logLevel == "warn" ? LogLevel::Warn
                          : logLevel == "debug" ? LogLevel::Debug
                                                : LogLevel::Info;
  gLogLevelAtomic.store(int(mapped), std::memory_order_relaxed);
  if (dlnaName.empty()) dlnaName = "Radio 305";
  airplayName = trim(airplayName);
  if (airplayName.empty()) airplayName = "Radio 305";
  in_addr addr{};
  if (inet_pton(AF_INET, netBind.c_str(), &addr) != 1) {
    logf("config: net_bind='%s' is not an IPv4 address: using 127.0.0.1", netBind.c_str());
    netBind = "127.0.0.1";
  }
  if (!dlnaBind.empty()) {
    in_addr dlnaAddr{};
    if (inet_pton(AF_INET, dlnaBind.c_str(), &dlnaAddr) != 1) {
      logf("config: dlna_bind='%s' is not an IPv4 address: clearing it (auto-detect)", dlnaBind.c_str());
      dlnaBind.clear();
    }
  }
  if (!airplayBind.empty()) {
    in_addr airplayAddr{};
    if (inet_pton(AF_INET, airplayBind.c_str(), &airplayAddr) != 1) {
      logf("config: airplay_bind='%s' is not an IPv4 address: clearing it (auto-detect)", airplayBind.c_str());
      airplayBind.clear();
    }
  }
  if (!dns.empty() && dns != "auto") {
    in_addr dnsAddr{};
    if (inet_pton(AF_INET, dns.c_str(), &dnsAddr) != 1) {
      logf("config: dns='%s' is not 'auto', empty or an IPv4 address: using auto", dns.c_str());
      dns.clear();
    }
  }
  if (!soloistWs.empty()) {
    const size_t colon = soloistWs.rfind(':');
    bool ok = colon != std::string::npos && colon > 0 && colon + 1 < soloistWs.size();
    if (ok) {
      const std::string portStr = soloistWs.substr(colon + 1);
      char* end = nullptr;
      errno = 0;
      const long p = std::strtol(portStr.c_str(), &end, 10);
      ok = end != portStr.c_str() && end && *end == '\0' && errno != ERANGE && p >= 1 && p <= 65535;
    }
    if (!ok) {
      logf("config: soloist_ws='%s' is not <host>:<port>: using 127.0.0.1:9090", soloistWs.c_str());
      soloistWs = "127.0.0.1:9090";
    }
  }
}

bool updateConfigFile(const std::string& path,
                      const std::vector<std::pair<std::string, std::string>>& updates, std::string* err) {
  const auto fail = [&err](const std::string& msg) {
    if (err) *err = msg;
    return false;
  };
  if (err) err->clear();
  if (path.empty()) return fail("updateConfigFile: empty path");

  // Validate everything before touching the file. Duplicate keys in updates
  // collapse to one entry (first position, last value), matching how
  // Config::load would see repeated lines.
  std::vector<std::pair<std::string, std::string>> wanted;
  for (const auto& kv : updates) {
    const std::string& key = kv.first;
    const std::string& value = kv.second;
    if (key.empty()) return fail("updateConfigFile: empty key");
    bool badKey = false;
    for (const unsigned char ch : key) {
      if (ch == '=' || std::isspace(ch)) badKey = true;
    }
    if (badKey) return fail("updateConfigFile: invalid key '" + key + "'");
    if (value.find_first_of("\r\n") != std::string::npos) {
      return fail("updateConfigFile: value for '" + key + "' contains CR/LF");
    }
    if (!isKnownConfigKey(key)) return fail("updateConfigFile: unknown config key '" + key + "'");
    std::string rangeMsg;
    if (!checkConfigRange(key, value, rangeMsg)) return fail(rangeMsg);
    if (!isValidConfigValue(key, value)) {
      return fail("updateConfigFile: invalid value '" + value + "' for '" + key + "'");
    }
    bool seen = false;
    for (auto& w : wanted) {
      if (w.first == key) {
        w.second = value;
        seen = true;
        break;
      }
    }
    if (!seen) wanted.emplace_back(key, value);
  }

  // Serialize concurrent in-process callers: the whole read-modify-write-
  // rename below must be atomic w.r.t. other updateConfigFile calls, or two
  // writers could read the same original and lose each other's updates.
  static std::mutex mu;
  std::lock_guard<std::mutex> guard(mu);

  struct stat st {};
  bool exists = false;
  if (::lstat(path.c_str(), &st) == 0) {
    exists = true;
    if (S_ISLNK(st.st_mode)) return fail("updateConfigFile: refusing symlink path '" + path + "'");
    if (!S_ISREG(st.st_mode)) return fail("updateConfigFile: not a regular file: '" + path + "'");
  } else if (errno != ENOENT) {
    const int e = errno;
    return fail("updateConfigFile: cannot stat '" + path + "': " + std::strerror(e));
  }

  std::string original;
  if (exists) {
    const int fd = ::open(path.c_str(), O_RDONLY | O_NOFOLLOW);
    if (fd < 0) {
      const int e = errno;
      return fail("updateConfigFile: cannot read '" + path + "': " + std::strerror(e));
    }
    char buf[4096];
    for (;;) {
      const ssize_t r = ::read(fd, buf, sizeof buf);
      if (r < 0) {
        if (errno == EINTR) continue;
        const int e = errno;
        ::close(fd);
        return fail("updateConfigFile: cannot read '" + path + "': " + std::strerror(e));
      }
      if (r == 0) break;
      original.append(buf, size_t(r));
    }
    ::close(fd);
  }

  // Rebuild line by line, keeping every untouched line byte-for-byte (body
  // and ending). Appended lines follow the file's CRLF style when it has one.
  std::string out;
  out.reserve(original.size() + path.size());
  std::vector<char> seen(wanted.size(), 0);
  std::string appendEnding = "\n";
  size_t pos = 0;
  while (pos < original.size()) {
    const size_t start = pos;
    while (pos < original.size() && original[pos] != '\n' && original[pos] != '\r') ++pos;
    const std::string body = original.substr(start, pos - start);
    std::string ending;
    if (pos < original.size()) {
      if (original[pos] == '\r' && pos + 1 < original.size() && original[pos + 1] == '\n') {
        ending = "\r\n";
        pos += 2;
      } else {
        ending = original[pos];
        ++pos;
      }
    }
    if (ending == "\r\n") appendEnding = "\r\n";

    bool rewrote = false;
    const std::string trimmedLine = trim(body);
    if (!trimmedLine.empty() && trimmedLine[0] != '#') {
      const auto eq = body.find('=');
      if (eq != std::string::npos) {
        const std::string key = trim(body.substr(0, eq));
        for (size_t i = 0; i < wanted.size(); ++i) {
          if (wanted[i].first == key) {
            out += wanted[i].first;
            out += '=';
            out += wanted[i].second;
            out += ending;
            seen[i] = 1;
            rewrote = true;
            break;
          }
        }
      }
    }
    if (!rewrote) {
      out += body;
      out += ending;
    }
  }
  // Config::load splits lines on '\n' only, so a trailing lone '\r' still
  // needs a separator before the appended keys.
  bool needSeparator = !out.empty() && out.back() != '\n';
  for (size_t i = 0; i < wanted.size(); ++i) {
    if (seen[i]) continue;
    if (needSeparator) {
      out += appendEnding;
      needSeparator = false;
    }
    out += wanted[i].first;
    out += '=';
    out += wanted[i].second;
    out += appendEnding;
  }

  // Atomic publish through the shared helper: a uniquely named, exclusively
  // created temp in the same directory (never followed, retried on a name
  // collision), write-all, fsync, close and rename over path; the temp is
  // unlinked on any failure.
  std::string werr;
  if (!atomic_file::write(path, out, &werr)) {
    return fail("updateConfigFile: cannot write '" + path + "': " + werr);
  }
  // The helper publishes at 0600; an existing file keeps its permissions
  // across the rename (best effort: a filesystem that refuses chmod still
  // updates).
  if (exists && static_cast<mode_t>(st.st_mode & 0777) != 0600) {
    (void)::chmod(path.c_str(), static_cast<mode_t>(st.st_mode & 0777));
  }
  // Best-effort fsync of the parent directory so the rename itself is
  // durable. Some platforms/filesystems (PS5) refuse directory fsync with
  // EINVAL, EROFS or EBADF: those (and any other failure here) are ignored,
  // since the rename has already succeeded.
  {
    std::string dir = path;
    const auto slash = dir.find_last_of('/');
    if (slash == std::string::npos) dir = ".";
    else if (slash == 0) dir = "/";
    else dir.resize(slash);
    const int dfd = ::open(dir.c_str(), O_RDONLY);
    if (dfd >= 0) {
      while (::fsync(dfd) != 0 && errno == EINTR) {
      }
      ::close(dfd);
    }
  }
  return true;
}

}  // namespace sr
