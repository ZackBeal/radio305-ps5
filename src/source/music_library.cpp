// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 ZackBeal
#include "music_library.hpp"

#include <dirent.h>
#include <sys/stat.h>

#include <algorithm>
#include <cstdio>
#include <cstring>

#include "../art/cover_art.hpp"
#include "../platform/platform.hpp"
#include "audio_decoder.hpp"

namespace sr {

namespace {

bool isDir(const std::string& p) {
  struct stat st;
  return stat(p.c_str(), &st) == 0 && S_ISDIR(st.st_mode);
}
bool exists(const std::string& p) {
  struct stat st;
  return stat(p.c_str(), &st) == 0;
}
std::vector<std::string> listDir(const std::string& dir) {
  std::vector<std::string> out;
  if (DIR* d = opendir(dir.c_str())) {
    while (dirent* e = readdir(d))
      if (e->d_name[0] != '.') out.emplace_back(e->d_name);
    closedir(d);
  }
  std::sort(out.begin(), out.end());
  return out;
}
std::string lowerExt(const std::string& n) {
  const size_t d = n.rfind('.');
  std::string e = d == std::string::npos ? "" : n.substr(d + 1);
  for (auto& c : e)
    if (c >= 'A' && c <= 'Z') c = char(c - 'A' + 'a');
  return e;
}
bool loadCover(const std::string& path, std::vector<uint8_t>& rgba) {
  std::string bytes, err;
  if (!readFile(path, bytes)) return false;
  if (decodeCover(reinterpret_cast<const uint8_t*>(bytes.data()), bytes.size(), rgba, err)) return true;
  logf("music: cover %s: %s", path.c_str(), err.c_str());
  return false;
}

}  // namespace

int MusicLibrary::folderIndex(const std::string& name) {
  for (size_t k = 0; k < folders_.size(); ++k)
    if (folders_[k].name == name) return int(k);
  if (folders_.size() >= kMaxFolders) return -1;
  folders_.push_back({});
  folders_.back().name = name;
  scanDedup_.emplace_back();  // stay index-aligned with folders_
  return int(folders_.size() - 1);
}

void MusicLibrary::scanDir(const std::string& dir, const std::string& folderName) {
  int f = -1;
  for (const auto& n : listDir(dir)) {
    if (!isAudioFile(n)) continue;
    const std::string path = dir + "/" + n;
    if (isDir(path)) continue;
    if (f < 0) {
      if ((f = folderIndex(folderName)) < 0) {
        logf("music: more than %zu folders: %s left out", kMaxFolders, dir.c_str());
        return;
      }
      if (folders_[size_t(f)].dirs.size() < 4) folders_[size_t(f)].dirs.push_back(dir);
    }
    auto& tr = folders_[size_t(f)].tracks;
    // The same song on the PS5 and on USB: keep one (the PS5 folder is scanned first).
    auto& seen = scanDedup_[size_t(f)];
    if (seen.insert(n).second) tr.push_back(path);
  }
}

// station.txt (first line that isn't empty or #) = the wheel name; cover.png/jpg/jpeg,
// else the first .png/.jpg/.jpeg in the folder = the picture.
void MusicLibrary::stationInfo(MusicFolder& f) const {
  f.shown = f.name;
  for (const auto& d : f.dirs) {
    std::string txt;
    if (readFile(d + "/station.txt", txt)) {
      size_t p = 0;
      while (p < txt.size()) {
        size_t e = txt.find('\n', p);
        if (e == std::string::npos) e = txt.size();
        std::string l = txt.substr(p, e - p);
        p = e + 1;
        while (!l.empty() && (l.back() == '\r' || l.back() == ' ')) l.pop_back();
        size_t a = 0;
        while (a < l.size() && (l[a] == ' ' || l[a] == '\t')) ++a;
        l.erase(0, a);
        if (l.empty() || l[0] == '#') continue;
        f.shown = l;
        break;
      }
    }
    static const char* const kCovers[] = {"cover.png", "cover.jpg", "cover.jpeg", "cover.PNG", "cover.JPG"};
    for (const char* c : kCovers)
      if (f.cover.empty() && exists(d + "/" + c)) loadCover(d + "/" + c, f.cover);
    if (f.cover.empty())
      for (const auto& n : listDir(d)) {
        const std::string e = lowerExt(n);
        if ((e == "png" || e == "jpg" || e == "jpeg") && loadCover(d + "/" + n, f.cover)) break;
      }
  }
}

void MusicLibrary::scan(const std::string& radioDir, const std::vector<std::string>& extraRoots,
                        const std::string& spotifyName, const std::vector<uint8_t>& spotifyCover) {
  folders_.clear();
  scanDedup_.clear();
  settings_ = {};
  std::string txt;
  if (!radioDir.empty() && readFile(radioDir + "/radio.txt", txt)) {
    if (txt.find("shuffle=0") != std::string::npos) settings_.shuffle = false;
    if (txt.find("tags=0") != std::string::npos) settings_.tags = false;
  }
  // Folder 0: Spotify. A radio/<spotifyName>/ folder only styles it (station.txt, cover).
  MusicFolder sp;
  sp.name = spotifyName;
  sp.kind = FolderKind::Spotify;
  if (!radioDir.empty() && isDir(radioDir + "/" + spotifyName)) sp.dirs.push_back(radioDir + "/" + spotifyName);
  folders_.push_back(sp);
  scanDedup_.emplace_back();  // index 0: Spotify has no scanned tracks

  std::vector<std::string> roots{radioDir};  // (empty = Spotify only: music=0)
  roots.insert(roots.end(), extraRoots.begin(), extraRoots.end());
  for (const auto& root : roots) {
    if (root.empty() || !isDir(root)) continue;
    scanDir(root, rootName_);
    for (const auto& n : listDir(root)) {
      const std::string p = root + "/" + n;
      if (n == spotifyName || n == "covers" || n.size() >= 64 || !isDir(p)) continue;
      scanDir(p, n);
    }
  }
  for (auto& f : folders_) {
    std::sort(f.tracks.begin(), f.tracks.end());
    stationInfo(f);
  }
  if (folders_[0].cover.empty()) folders_[0].cover = spotifyCover;
  scanDedup_.clear();  // transient: only the scan needs the per-folder basename sets
  scanDedup_.shrink_to_fit();
}

bool MusicLibrary::addDlnaFolder(const std::string& shown) {
  const std::string name = shown.empty() ? "DLNA" : shown;
  if (folders_.size() >= kMaxFolders) return false;
  for (const auto& f : folders_)
    if (f.isDlna() || f.shown == name) return false;
  folders_.push_back({});
  MusicFolder& f = folders_.back();
  f.name = name;
  f.shown = f.name;
  f.kind = FolderKind::Dlna;
  return true;
}

bool MusicLibrary::addAirPlayFolder(const std::string& shown) {
  const std::string name = shown.empty() ? "AirPlay" : shown;
  if (folders_.size() >= kMaxFolders) return false;
  for (const auto& f : folders_)
    if (f.isAirPlay() || f.shown == name) return false;
  folders_.push_back({});
  MusicFolder& f = folders_.back();
  f.name = name;
  f.shown = f.name;
  f.kind = FolderKind::AirPlay;
  return true;
}

size_t MusicLibrary::trackCount() const {
  size_t n = 0;
  for (const auto& f : folders_) n += f.tracks.size();
  return n;
}

int MusicLibrary::startFolder(const std::string& lastFile) const {
  if (folders_.size() > 1 && !lastFile.empty()) {
    std::string last;
    if (readFile(lastFile, last)) {
      last = last.substr(0, last.find_first_of("\r\n"));
      for (size_t i = 0; i < folders_.size(); ++i)
        if (!last.empty() && folders_[i].shown == last &&
            (folders_[i].isSpotify() || folders_[i].isDlna() || folders_[i].isAirPlay() || !folders_[i].tracks.empty()))
          return int(i);
    }
  }
  return 0;
}

}  // namespace sr
