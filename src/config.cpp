// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 ZackBeal
#include "config.hpp"

#include <arpa/inet.h>
#include <sys/socket.h>
#include <cstdlib>
#include <sstream>

#include "platform/platform.hpp"

namespace sr {

namespace {
std::string trim(const std::string& s) {
  const auto b = s.find_first_not_of(" \t\r\n");
  if (b == std::string::npos) return "";
  const auto e = s.find_last_not_of(" \t\r\n");
  return s.substr(b, e - b + 1);
}
}  // namespace

bool Config::set(const std::string& key, const std::string& v) {
  if (key == "source") source = v;
  else if (key == "sink") sink = v;
  else if (key == "wav") wav = v;
  else if (key == "title") title = v;
  else if (key == "artist") artist = v;
  else if (key == "cover") cover = v;
  else if (key == "volume") volume = std::atoi(v.c_str());
  else if (key == "boost_db") boostDb = float(std::atof(v.c_str()));
  else if (key == "net_port") netPort = std::atoi(v.c_str());
  else if (key == "net_bind") netBind = v;
  else if (key == "soloist_ws") soloistWs = v;
  else if (key == "dns") dns = v;
  else if (key == "music") music = v != "0";
  else if (key == "sigs") sigs = v;
  else if (key == "sigs_unchecked") sigsUnchecked = v == "1";
  else if (key == "wheel_hint") wheelHint = v != "0";
  else if (key == "wheel_icon") wheelIcon = v != "0";
  else if (key == "online_covers") onlineCovers = v == "1";
  else if (key == "ca_bundle") caBundle = v;
  else if (key == "cover_source") coverSource = v == "musicbrainz" ? v : "deezer";
  else if (key == "live_label") liveLabel = v == "0" ? 0 : v == "watch" ? 1 : 2;
  else if (key == "song_line") songLine = v == "1";
  else if (key == "radio_station") {
    if (v.empty() || v == "thrillbilly") radioStation = 0xFD094486u;
    else if (v == "vault") radioStation = 0x914C61B6u;
    else {
      char* end = nullptr;
      const unsigned long h = std::strtoul(v.c_str(), &end, 16);
      if (!end || *end || !h || h > 0xFFFFFFFFul) {
        logf("config: radio_station=%s: not thrillbilly, vault or a hex hash; using thrillbilly", v.c_str());
        radioStation = 0xFD094486u;
      } else {
        radioStation = uint32_t(h);
      }
    }
  }
  else if (key == "dlna") dlna = v == "1";
  else if (key == "dlna_port") dlnaPort = std::atoi(v.c_str());
  else if (key == "dlna_name") dlnaName = v;
  else if (key == "dlna_bind") dlnaBind = v;
  else if (key == "radio_dir") radioDir = v;
  else if (key == "spotify_folder") spotifyFolder = v;
  else if (key == "local_name") localName = v;
  else if (key == "music_boost_db") musicBoostDb = float(std::atof(v.c_str()));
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
  for (int i = 1; i + 1 < argc; i += 2) {
    std::string k = argv[i];
    if (k.rfind("--", 0) == 0 && c.set(k.substr(2), argv[i + 1])) continue;
    logf("args: ignoring '%s'", argv[i]);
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
  fit(netPort, 1, 65535, "net_port");
  fit(dlnaPort, 1, 65535, "dlna_port");
  if (dlnaName.empty()) dlnaName = "Radio 305";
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
}

}  // namespace sr
