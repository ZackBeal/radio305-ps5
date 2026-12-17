// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 ZackBeal
#pragma once
// The inputs of our station: Spotify first, then your music. radio_dir (default
// /data/radio305/music; /data/vi-patch/radio is still scanned if present) and /mnt/usb0..7/radio: the songs
// right in it are one input (local_name, "Local"), every subfolder is one more; copies of a
// folder on the console and on USB merge. A folder's station.txt is its shown name, its
// cover.png / cover.jpg its picture; radio.txt sets shuffle= and tags=.
#include <cstdint>
#include <string>
#include <unordered_set>
#include <vector>

namespace sr {

enum class FolderKind { Files, Spotify, Dlna, AirPlay };

struct MusicFolder {
  std::string name;   // folder name (the root name = songs right in radio/)
  std::string shown;  // the wheel name: station.txt, else the folder name
  std::vector<std::string> dirs;    // where it was found (PS5 and USB copies merge)
  std::vector<std::string> tracks;  // full paths, sorted by name
  std::vector<uint8_t> cover;       // 128x128 RGBA, empty = none (the "no artwork" picture shows)
  FolderKind kind = FolderKind::Files;
  bool isSpotify() const { return kind == FolderKind::Spotify; }
  bool isDlna() const { return kind == FolderKind::Dlna; }
  bool isAirPlay() const { return kind == FolderKind::AirPlay; }
};

struct RadioSettings {  // radio/radio.txt
  bool shuffle = true;
  bool tags = true;
};

class MusicLibrary {
 public:
  static constexpr size_t kMaxFolders = 16;

  // radioDir: /data/radio305/music. extraRoots: legacy and USB radio dirs. spotifyName: folder 0.
  // spotifyCover: cover for folder 0 when radio/<spotifyName>/ has none (last album art).
  // The name of the songs right in radio/ (default "Local"); call before scan.
  void setRootName(std::string n) { if (!n.empty()) rootName_ = std::move(n); }
  void scan(const std::string& radioDir, const std::vector<std::string>& extraRoots, const std::string& spotifyName,
            const std::vector<uint8_t>& spotifyCover);
  // The folder to start on: the one named in lastFile (its shown name, as StationSwitch writes
  // it), if it still exists and can play; else Spotify.
  int startFolder(const std::string& lastFile) const;
  // Append the DLNA input (no tracks of its own; what plays comes from the renderer). An empty
  // name shows as "DLNA". Returns false without mutating folders_ if kMaxFolders folders are
  // already present, a DLNA folder already exists, or any existing folder has the same shown
  // name (startFolder() restores by shown name).
  bool addDlnaFolder(const std::string& shown = "DLNA");
  // Append the AirPlay input (no tracks of its own; what plays comes from the receiver). An empty
  // name shows as "AirPlay". Returns false without mutating folders_ if kMaxFolders folders are
  // already present, an AirPlay folder already exists, or any existing folder has the same shown
  // name (startFolder() restores by shown name).
  bool addAirPlayFolder(const std::string& shown = "AirPlay");

  const std::vector<MusicFolder>& folders() const { return folders_; }
  const RadioSettings& settings() const { return settings_; }
  size_t trackCount() const;

 private:
  void scanDir(const std::string& dir, const std::string& folderName);
  std::string rootName_ = "Local";
  int folderIndex(const std::string& name);
  void stationInfo(MusicFolder& f) const;

  std::vector<MusicFolder> folders_;
  // Per folder, the basenames already taken (index-aligned with folders_): one song on the
  // console and on USB is kept once. Only lives during scan(), so a scan stays linear.
  std::vector<std::unordered_set<std::string>> scanDedup_;
  RadioSettings settings_;
};

}  // namespace sr
