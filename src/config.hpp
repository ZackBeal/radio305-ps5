#pragma once
// Settings. elfldr can't pass argv, so on the console they come from
// <kDataDir>/config.txt (key=value, # comments). On host, --key value overrides.
//
//   source=tone|wav|spotify|net  test tone, looping WAV, Spotify via cspot, or a PC bridge
//   sink=vipatch|tcp          game radio via VI-Patch, or raw PCM on TCP :9203
//   wav=/data/spotify-radio/test.wav
//   title=...  artist=...     wheel label for the wav source
//   cover=/data/spotify-radio/cover.jpg   wheel icon for tone/wav (Spotify uses album art)
//   name=PS5 Radio            Spotify Connect device name
//   volume=100                0..100, the station's own gain
//   boost_db=6                make-up gain in dB (Spotify is quieter than GTA's stations); 0 = off
//   net_port=9204             source=net: TCP port the PC bridge connects to
//   soloist_ws=127.0.0.1:9090 source=net: Soloist runs on the console (port/slx); take track
//                             info/covers from its API and send the wheel's skip/prev/pause to it
//   dns=192.0.2.1             DNS server for cover downloads (your router; the payload has no
//                             resolver of its own). Empty = no album art
//   debug=1                   verbose cspot/bell log
//   diag_onfoot=1             log the game's vehicle-radio state and hook counters (read only)
//   music=1                   with sink=vipatch: Spotify is folder 0 of VI-Patch's Custom radio and
//                             your music folders (radio_dir, USB:/radio) follow it; L3 on the
//                             wheel switches. 0 = Spotify only.
//   radio_dir=/data/vi-patch/radio
//   spotify_folder=Spotify    the Spotify folder's name on the wheel (a radio_dir/<name>/ folder
//                             can hold its station.txt and cover.png)
//   music_boost_db=0          make-up gain for music files (boost_db is Spotify's)
#include <string>

namespace sr {

struct Config {
  std::string source;  // default resolved in load()
  std::string sink = "vipatch";
  std::string wav = "/data/spotify-radio/test.wav";
  std::string title = "Test track";
  std::string artist;
  std::string cover;  // optional JPEG/PNG for the wheel icon (tone/wav sources)
  std::string deviceName = "PS5 Radio";
  int volume = 100;
  float boostDb = 6.0f;  // make-up gain before the game, with a peak limiter
  bool debug = false;  // debug=1: verbose cspot log
  bool radioDiag = false;  // diag_onfoot=1: log vehicle radio state + hook counters
  int netPort = 9204;  // source=net listen port
  std::string soloistWs;  // source=net with Soloist on this console: its --ws address
  bool music = true;
  std::string radioDir = "/data/vi-patch/radio";
  std::string spotifyFolder = "Spotify";
  float musicBoostDb = 0.0f;
  std::string dns;  // DNS server for cover downloads (the payload has no resolver)

  // Reads <kDataDir>/config.txt if present, then argv overrides.
  static Config load(int argc, char** argv);
  bool set(const std::string& key, const std::string& value);
};

}  // namespace sr
