// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 ZackBeal
#pragma once
// Settings. elfldr can't pass argv, so on the console they come from <kDataDir>/config.txt
// (key=value, # comments; unknown keys are logged and ignored). On host, --key value overrides.
// Values out of range are clamped. examples/radio305.config.txt is a commented starting point.
//
// What plays
//   source=net                Spotify over TCP (Soloist via slx's fake libpulse, or a PC bridge);
//                             tone = a 440 Hz test tone, wav = a looping WAV (tests without Spotify)
//   net_port=9204             where source=net listens (slx.conf's audio output points here)
//   net_bind=127.0.0.1        IPv4 bind address for source=net and sink=tcp; 0.0.0.0 opts into LAN
//   soloist_ws=127.0.0.1:9090 Soloist's WebSocket API: song, album art, skip/previous/pause
//   music=1                   your music folders (radio_dir, /mnt/usb0..7/radio) as more inputs after Spotify
//   radio_dir=/data/radio305/music   its subfolders = inputs; the songs right in it = local_name
//                             (/data/vi-patch/radio, if present, is still scanned as an extra root)
//   dlna=1                    enable the DLNA MediaRenderer input (opt-in, default off)
//   dlna_port=9205            HTTP/SOAP port for the DLNA renderer
//   dlna_name=Radio 305       friendly name shown to DLNA apps
//   dlna_bind=                optional IPv4 bind override (empty = auto-detect)
//   airplay=1                 enable the AirPlay input (opt-in, default off)
//   airplay_port=9206         port for the AirPlay input
//   airplay_name=Radio 305    friendly name shown to AirPlay apps
//   airplay_bind=             optional IPv4 bind override (empty = auto-detect)
//   spotify_folder=Spotify    Spotify's input name (a radio_dir/<name>/ folder can hold its station.txt)
//   local_name=Local          the input made of the songs right in radio_dir
//   wav=/data/radio305/test.wav  title=...  artist=...   (source=wav)
//   cover=/data/radio305/cover.jpg   wheel picture for tone/wav
//
// Where it plays
//   sink=native               our own mixer and station in the game; tcp = raw s16le 48 kHz
//                             stereo on :9203 instead (debugging without the game)
//   radio_station=thrillbilly the hidden station we take over: thrillbilly (Thrillbilly Mud Club
//                             Radio), vault (The Vault Radio, unproven) or a station name hash in hex
//   sigs=/data/radio305/gta6-sigs.txt  the game's addresses (host: sigscan EBOOT export)
//   sigs_unchecked=0         1 = allow an older export without live checks as a fallback
//
// Sound
//   volume=100                0..100, the station's own level
//   boost_db=6                Spotify's make-up gain in dB, with a peak limiter (-24..18; 0 = off):
//                             Spotify is mastered quieter than GTA's stations
//   music_boost_db=0          the same for your music files
//   airplay_boost_db=6        the same for AirPlay (fixed unity digital volume)
//
// The wheel
//   wheel_hint=auto           the control hint line under the song: off | minimal | auto | always
//                             (legacy 0=off, 1=always); /data/radio305/wheel-hint.txt overrides
//                             its text live while the input is skippable
//   wheel_icon=1              album art (or the input's picture) on the station's wheel icon
//   live_label=1              the open wheel shows a new song at once; watch = log only; 0 = off
//   song_line=0               1 = use the game's song line when the station has a title text
//                             (experimental: v1 shows only the first song; leave it at 0)
//   settings_menu=1           the 'Radio 305' section in Pause -> Settings -> Audio; 0 = off
//
// Album art and network
//   dns=192.0.2.1             DNS server for cover downloads (the payload has no resolver of its
//                             own). Empty or auto = the console's own, from its network settings
//   ca_bundle=/data/soloist/ca-bundle.pem   CA certificates (PEM) for HTTPS (Soloist's own bundle)
//   online_covers=0           1 = a local song with no cover of its own (and none in its folder) gets
//                             one looked up by artist + title (sends both there; HTTPS; needs dns=);
//                             cached in /data/radio305/cover-cache
//   cover_source=deezer       deezer (the most played version) or musicbrainz (towards the original album)
//
// Diagnostics
//   health_tracks=0           1 = health.txt includes the current title/artist (redacted); 0 = only track=yes/no
#include <cstdint>
#include <string>
#include <utility>
#include <vector>

#include "game/radio_hint.hpp"

namespace sr {

struct Config {
  std::string source = "net";
  std::string sink = "native";
  std::string wav = "/data/radio305/test.wav";
  std::string title = "Test track";
  std::string artist;
  std::string cover;  // optional JPEG/PNG for the wheel icon (tone/wav sources)
  int volume = 100;
  float boostDb = 6.0f;  // make-up gain before the game, with a peak limiter
  int netPort = 9204;  // source=net listen port
  std::string netBind = "127.0.0.1";
  std::string soloistWs = "127.0.0.1:9090";  // Soloist's --ws API (empty = none, e.g. a PC bridge)
  bool music = true;
  bool spotify = true;  // Spotify input enabled, default on
  std::string titleId;  // title_id= override, empty/auto matches known GTA VI Title IDs
  std::string sigs = "/data/radio305/gta6-sigs.txt";  // sigscan export of the game's addresses
  bool sigsUnchecked = false;
  HintMode wheelHint = HintMode::Auto;
  bool wheelIcon = true;                // wheel_icon=0: the station keeps its own icon
  bool onlineCovers = false;            // online_covers=1: look up covers for local songs without one
  std::string caBundle = "/data/soloist/ca-bundle.pem";  // ca_bundle=: CAs for HTTPS (Soloist's)
  std::string coverSource = "deezer";   // cover_source=deezer|musicbrainz
  int liveLabel = 2;                    // live_label=1 (2 = on, the default) | watch (1: log only) | 0
  bool songLine = false;                // song_line=0|1; fall back to the name text during gaps
  bool settingsMenu = true;             // settings_menu=0: no 'Radio 305' section in Pause -> Settings -> Audio
  bool healthTracks = false;            // health_tracks=0|1: include title/artist in health.txt (default off)
  std::string logLevel = "info";        // log_level=err|warn|info|debug (published by clamp())
  uint32_t radioStation = 0xFD094486u;  // the hidden station taken over (Thrillbilly)
  std::string radioDir = "/data/radio305/music";
  std::string spotifyFolder = "Spotify";
  std::string localName = "Local";
  float musicBoostDb = 0.0f;
  float airplayBoostDb = 6.0f;  // AirPlay make-up gain before the game, with a peak limiter
  std::string dns;  // DNS server for cover downloads (the payload has no resolver)
  bool dlna = false;                    // dlna=1: enable DLNA MediaRenderer input (opt-in, default off)
  int dlnaPort = 9205;                  // dlna_port=9205: HTTP/SOAP port for DLNA renderer
  std::string dlnaName = "Radio 305";   // dlna_name=Radio 305: friendly name shown to DLNA apps
  std::string dlnaBind;                 // dlna_bind=: optional IPv4 override (empty = auto-detect)
  bool airplay = false;                 // airplay=1: enable AirPlay input (opt-in, default off)
  uint16_t airplayPort = 9206;          // airplay_port=9206: port for the AirPlay input
  std::string airplayName = "Radio 305";  // airplay_name=Radio 305: friendly name shown to AirPlay apps
  std::string airplayBind;              // airplay_bind=: optional IPv4 override (empty = auto-detect)

  // Reads <kDataDir>/config.txt if present, then argv overrides; clamps what's out of range.
  static Config load(int argc, char** argv);
  bool set(const std::string& key, const std::string& value);
  void clamp();
};

// Atomically applies key=value updates to the config file at path: existing
// comments, blank lines, unknown keys, ordering and line endings are preserved,
// updated keys are rewritten in place (every occurrence), missing keys are
// appended. Unknown/invalid updates and symlink targets are refused without
// modifying the file; on failure *err (if given) holds a message.
bool updateConfigFile(const std::string& path, const std::vector<std::pair<std::string, std::string>>& updates,
                      std::string* err = nullptr);

}  // namespace sr
