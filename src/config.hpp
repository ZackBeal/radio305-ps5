#pragma once
// Settings. elfldr can't pass argv, so on the console they come from <kDataDir>/config.txt
// (key=value, # comments; unknown keys are logged and ignored). On host, --key value overrides.
// Values out of range are clamped. examples/spotify-radio.config.txt is a commented starting point.
//
// What plays
//   source=net                Spotify over TCP (Soloist via slx's fake libpulse, or a PC bridge);
//                             tone = a 440 Hz test tone, wav = a looping WAV (tests without Spotify)
//   net_port=9204             where source=net listens (slx.conf's audio output points here)
//   soloist_ws=127.0.0.1:9090 Soloist's WebSocket API: song, album art, skip/previous/pause
//   music=1                   your music folders (radio_dir, USB:/radio) as more inputs after Spotify
//   radio_dir=/data/vi-patch/radio   its subfolders = inputs; the songs right in it = local_name
//   spotify_folder=Spotify    Spotify's input name (a radio_dir/<name>/ folder can hold its station.txt)
//   local_name=Local          the input made of the songs right in radio_dir
//   wav=/data/spotify-radio/test.wav  title=...  artist=...   (source=wav)
//   cover=/data/spotify-radio/cover.jpg   wheel picture for tone/wav
//
// Where it plays
//   sink=native               our own mixer in the game (recommended); vipatch = through VI-Patch's
//                             Custom radio (legacy); tcp = raw s16le 48 kHz stereo on :9203 (debug)
//   vipatch=0                 sink=native: 0 = we unlock, name and label the station ourselves (no
//                             VI-Patch); 1 = VI-Patch does that part (legacy)
//   radio_station=thrillbilly the hidden station we take over: thrillbilly (Thrillbilly Mud Club
//                             Radio), vault (The Vault Radio, unproven) or a station name hash in hex
//   native_station=           instead: play on this station's sound id ("tuned" = whichever is tuned
//                             when the mixer installs). Testing only; needs vipatch=1
//   sigs=/data/sr/gta6-sigs.txt  the game's addresses (host: sigscan EBOOT export)
//
// Sound
//   volume=100                0..100, the station's own level
//   boost_db=6                Spotify's make-up gain in dB, with a peak limiter (-24..18; 0 = off):
//                             Spotify is mastered quieter than GTA's stations
//   music_boost_db=0          the same for your music files
//
// The wheel (sink=native vipatch=0)
//   wheel_hint=1              the "[L2] [R2] Skip   Both: Input" line under the song
//                             (/data/spotify-radio/wheel-hint.txt overrides its text live)
//   wheel_icon=1              album art (or the input's picture) on the station's wheel icon
//   live_label=1              the open wheel shows a new song at once; watch = log only; 0 = off
//
// Album art and network
//   dns=192.0.2.1             DNS server for cover downloads (your router; the payload has no
//                             resolver of its own). Empty = no album art from the network
//   ca_bundle=/data/soloist/ca-bundle.pem   CA certificates (PEM) for HTTPS (Soloist's own bundle)
//   online_covers=0           1 = a local song with no cover of its own (and none in its folder) gets
//                             one looked up by artist + title (sends both there; HTTPS; needs dns=);
//                             cached in /data/spotify-radio/cover-cache
//   cover_source=deezer       deezer (the most played version) or musicbrainz (towards the original album)
//
// Diagnostics
//   diag_onfoot=1             sink=vipatch: log the game's vehicle-radio state (read only)
#include <cstdint>
#include <string>

namespace sr {

struct Config {
  std::string source = "net";
  std::string sink = "vipatch";
  std::string wav = "/data/spotify-radio/test.wav";
  std::string title = "Test track";
  std::string artist;
  std::string cover;  // optional JPEG/PNG for the wheel icon (tone/wav sources)
  int volume = 100;
  float boostDb = 6.0f;  // make-up gain before the game, with a peak limiter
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
  int liveLabel = 2;                    // live_label=1 (2 = on, the default) | watch (1: log only) | 0
  uint32_t radioStation = 0xFD094486u;  // sink=native: the hidden station taken over (Thrillbilly)
  std::string radioDir = "/data/vi-patch/radio";
  std::string spotifyFolder = "Spotify";
  std::string localName = "Local";
  float musicBoostDb = 0.0f;
  std::string dns;  // DNS server for cover downloads (the payload has no resolver)

  // Reads <kDataDir>/config.txt if present, then argv overrides; clamps what's out of range.
  static Config load(int argc, char** argv);
  bool set(const std::string& key, const std::string& value);
  void clamp();
};

}  // namespace sr
