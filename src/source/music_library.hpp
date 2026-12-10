#pragma once
// Spotify as one more folder in VI-Patch's Custom radio. VI-Patch's design (issues
// #131/#149): the player scans /data/vi-patch/radio/ (and USB:/radio/), songs right in
// radio/ are folder "Custom", every subfolder is one more folder; it writes
// radio/folders.txt ("N" then "k|songs|cover 0/1|name") and radio/covers/<k>.rgba,
// and VI-Patch turns those into the folder names and pictures on the wheel. L3 with
// the wheel open on Custom = next folder, sent to the player as "folder k". We are
// the player, so we write that list with Spotify as folder 0 and the files after it,
// scanned by the same rules (station.txt = shown name, cover.png/jpg = picture).
#include <cstdint>
#include <string>
#include <vector>

namespace sr {

struct MusicFolder {
  std::string name;   // folder name ("Custom" = songs right in radio/)
  std::string shown;  // the wheel name: station.txt, else the folder name
  std::vector<std::string> dirs;    // where it was found (PS5 and USB copies merge)
  std::vector<std::string> tracks;  // full paths, sorted by name
  std::vector<uint8_t> cover;       // 128x128 RGBA, empty = VI-Patch's own icon
  bool spotify = false;
};

struct RadioSettings {  // VI-Patch's radio/radio.txt
  bool shuffle = true;
  bool tags = true;
};

class MusicLibrary {
 public:
  static constexpr size_t kMaxFolders = 16;  // VI-Patch's FIC_MAX

  // radioDir: /data/vi-patch/radio. extraRoots: USB radio dirs. spotifyName: folder 0.
  // spotifyCover: cover for folder 0 when radio/<spotifyName>/ has none (last album art).
  // The name of the songs right in radio/ (default "Custom", VI-Patch's); call before scan.
  void setRootName(std::string n) { if (!n.empty()) rootName_ = std::move(n); }
  void scan(const std::string& radioDir, const std::vector<std::string>& extraRoots, const std::string& spotifyName,
            const std::vector<uint8_t>& spotifyCover);
  // radio/folders.txt + radio/covers/<k>.rgba, exactly as VI-Patch's player writes them.
  bool writeForVipatch(std::string& err) const;
  // The folder VI-Patch starts on at game start: last-folder.txt by shown name,
  // else the first folder with songs (its fic_load).
  // The folder to start on: the one named in lastFile (default radio_dir/last-folder.txt,
  // VI-Patch's), if it still exists and can play; else Spotify.
  int startFolder(const std::string& lastFile = "") const;

  const std::vector<MusicFolder>& folders() const { return folders_; }
  const RadioSettings& settings() const { return settings_; }
  size_t trackCount() const;

 private:
  void scanDir(const std::string& dir, const std::string& folderName);
  std::string rootName_ = "Custom";
  int folderIndex(const std::string& name);
  void stationInfo(MusicFolder& f) const;

  std::string radioDir_;
  std::vector<MusicFolder> folders_;
  RadioSettings settings_;
};

}  // namespace sr
