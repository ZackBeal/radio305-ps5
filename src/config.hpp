#pragma once
// Settings. elfldr can't pass argv, so on the console they come from
// <kDataDir>/config.txt (key=value, # comments). On host, --key value overrides.
//
//   source=tone|wav|spotify|net  test tone, looping WAV, Spotify via cspot, or a PC bridge
//   sink=vipatch|native|tcp   game radio via VI-Patch's ring, via our own mixer in the game
//                             (native; VI-Patch still unlocks Custom and shows its label/icon),
//                             or raw PCM on TCP :9203
//   sigs=/data/sr/gta6-sigs.txt  sink=native: the game's addresses (sigscan EBOOT export)
//   native_station=31         sink=native: replace this station (sound id) instead of using the
//                             hidden one, e.g. to test without VI-Patch's unlock; "tuned" =
//                             whichever station is tuned when the mixer installs
//   vipatch=1                 sink=native: VI-Patch unlocks the station and shows its label, icon
//                             and controls (stage 1). 0 = no VI-Patch: we unlock the station, write
//                             its name and song, and keep the game's own song line off it
//                             (wheel controls and icon not yet without VI-Patch)
//   radio_station=thrillbilly sink=native: the hidden station we take over: thrillbilly
//                             (Thrillbilly Mud Club Radio, default), vault (The Vault Radio,
//                             unproven) or a station name hash in hex
//   wheel_hint=1              sink=native vipatch=0: the L2/R2 button hint under the song
//   wheel_icon=1              sink=native vipatch=0: album art (or a music folder's picture) on the
//                             station's wheel icon; 0 = the station's own icon
//   online_covers=0           1 = a local song with no cover of its own (and none in its folder)
//                             gets one looked up by artist + title (sends both there; HTTPS;
//                             needs dns=); cached in /data/spotify-radio/cover-cache
//   cover_source=deezer       deezer (popularity: the most played version) or musicbrainz (open
//                             data + Cover Art Archive: towards the original album)
//   ca_bundle=/data/soloist/ca-bundle.pem   CA certificates (PEM) for HTTPS
//   live_label=1              sink=native vipatch=0: the open wheel shows a new song / channel at
//                             once (one queued "select" event); watch = log only, 0 = off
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
//   local_name=Local          the channel name of the songs right in radio_dir (without VI-Patch;
//                             with it they stay "Custom", VI-Patch's name)
//   music_boost_db=0          make-up gain for music files (boost_db is Spotify's)
#include <cstdint>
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
  std::string sigs = "/data/sr/gta6-sigs.txt";  // sink=native: sigscan export of the game's addresses
  int nativeStation = -1;  // sink=native: station sound id to play on (-1 = the hidden station, -2 = tuned)
  bool vipatch = true;     // sink=native: VI-Patch unlocks/labels the station (stage 1); 0 = we do
  bool wheelHint = true;
  bool wheelIcon = true;                // wheel_icon=0: the station keeps its own icon
  bool onlineCovers = false;            // online_covers=1: look up covers for local songs without one
  std::string caBundle = "/data/soloist/ca-bundle.pem";  // ca_bundle=: CAs for HTTPS (Soloist's)
  std::string coverSource = "deezer";   // cover_source=deezer|musicbrainz
  int liveLabel = 2;                    // live_label=1 (2 = default on) | watch (1: log only) | 0                // wheel_hint=0: no trigger glyph line under the song
  uint32_t radioStation = 0xFD094486u;  // sink=native: the hidden station taken over (Thrillbilly)
  std::string radioDir = "/data/vi-patch/radio";
  std::string spotifyFolder = "Spotify";
  std::string localName = "Local";
  float musicBoostDb = 0.0f;
  std::string dns;  // DNS server for cover downloads (the payload has no resolver)

  // Reads <kDataDir>/config.txt if present, then argv overrides.
  static Config load(int argc, char** argv);
  bool set(const std::string& key, const std::string& value);
};

}  // namespace sr
