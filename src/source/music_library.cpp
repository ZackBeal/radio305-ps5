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
    const bool dup = std::any_of(tr.begin(), tr.end(), [&](const std::string& t) {
      return t.size() >= n.size() + 1 && t.compare(t.size() - n.size() - 1, std::string::npos, "/" + n) == 0;
    });
    if (!dup) tr.push_back(path);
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
  std::replace(f.shown.begin(), f.shown.end(), '|', '/');  // folders.txt uses |
  if (f.shown.size() > 60) f.shown.resize(60);              // VI-Patch keeps 63 bytes
}

void MusicLibrary::scan(const std::string& radioDir, const std::vector<std::string>& extraRoots,
                        const std::string& spotifyName, const std::vector<uint8_t>& spotifyCover) {
  radioDir_ = radioDir;
  folders_.clear();
  settings_ = {};
  std::string txt;
  if (readFile(radioDir + "/radio.txt", txt)) {
    if (txt.find("shuffle=0") != std::string::npos) settings_.shuffle = false;
    if (txt.find("tags=0") != std::string::npos) settings_.tags = false;
  }
  // Folder 0: Spotify. A radio/<spotifyName>/ folder only styles it (station.txt, cover).
  MusicFolder sp;
  sp.name = spotifyName;
  sp.spotify = true;
  for (const auto& root : std::vector<std::string>{radioDir}) {
    if (isDir(root + "/" + spotifyName)) sp.dirs.push_back(root + "/" + spotifyName);
  }
  folders_.push_back(sp);

  std::vector<std::string> roots{radioDir};
  roots.insert(roots.end(), extraRoots.begin(), extraRoots.end());
  for (const auto& root : roots) {
    if (!isDir(root)) continue;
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
}

size_t MusicLibrary::trackCount() const {
  size_t n = 0;
  for (const auto& f : folders_) n += f.tracks.size();
  return n;
}

bool MusicLibrary::writeForVipatch(std::string& err) const {
  const std::string covers = radioDir_ + "/covers";
  ensureDir(covers.c_str());
  std::string list = std::to_string(folders_.size()) + "\n";
  for (size_t k = 0; k < folders_.size(); ++k) {
    const auto& f = folders_[k];
    const std::string cp = covers + "/" + std::to_string(k) + ".rgba";
    bool cover = false;
    if (f.cover.size() == kIconBytes) {
      if (FILE* o = std::fopen(cp.c_str(), "wb")) {
        cover = std::fwrite(f.cover.data(), 1, f.cover.size(), o) == f.cover.size();
        std::fclose(o);
      }
    } else {
      std::remove(cp.c_str());
    }
    // Spotify has no files; "1 song" keeps it in VI-Patch's L3 rotation.
    const size_t songs = f.spotify ? 1 : f.tracks.size();
    list += std::to_string(k) + "|" + std::to_string(songs) + "|" + (cover ? "1" : "0") + "|" + f.shown + "\n";
  }
  for (size_t k = folders_.size(); k < kMaxFolders; ++k)  // stale pictures of folders that are gone
    std::remove((covers + "/" + std::to_string(k) + ".rgba").c_str());
  const std::string tmp = radioDir_ + "/folders.txt.tmp", dst = radioDir_ + "/folders.txt";
  FILE* o = std::fopen(tmp.c_str(), "w");
  if (!o) {
    err = "cannot write " + tmp;
    return false;
  }
  const bool ok = std::fwrite(list.data(), 1, list.size(), o) == list.size();
  std::fclose(o);
  if (!ok || std::rename(tmp.c_str(), dst.c_str())) {
    err = "cannot write " + dst;
    return false;
  }
  return true;
}

int MusicLibrary::startFolder(const std::string& lastFile) const {
  int k = 0;  // VI-Patch: the first folder with songs; Spotify (folder 0) always counts
  if (folders_.size() > 1) {
    std::string last;
    if (readFile(lastFile.empty() ? radioDir_ + "/last-folder.txt" : lastFile, last)) {
      last = last.substr(0, last.find_first_of("\r\n"));
      for (size_t i = 0; i < folders_.size(); ++i)
        if (!last.empty() && folders_[i].shown == last && (folders_[i].spotify || !folders_[i].tracks.empty()))
          return int(i);
    }
  }
  return k;
}

}  // namespace sr
