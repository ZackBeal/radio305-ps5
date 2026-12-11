// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 ZackBeal
// radio305-core.elf: Spotify (Soloist) and your music on a GTA VI radio station.
//
// Settings: <kDataDir>/config.txt (every key is documented in config.hpp); on host also
// --key value. The defaults are the usual setup: source=net (Soloist's audio through slx's fake
// libpulse), soloist_ws (its API: song, art, skip), sink=native (our mixer and our station in
// the game).
// Stop: create <kDataDir>/quit (e.g. upload an empty file over FTP). The payload deletes it,
// puts the game back as it was (station, icon, mixer hook) and exits.
#include <signal.h>
#include <unistd.h>

#include <cstdio>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <memory>
#include <string>
#include <thread>
#include <vector>

#include "art/cover_art.hpp"
#include "art/online_cover.hpp"
#include "net/http.hpp"
#include "audio/pcm_pipeline.hpp"
#include "config.hpp"
#include "game/game_memory.hpp"
#include "platform/platform.hpp"
#ifdef SR_PS5
#include "platform/ps5_dns.h"
#endif
#include "sink/sinks.hpp"
#include "game/game_kernel.hpp"
#include "game/sig_values.hpp"
#include "sink/native_sink.hpp"
#include "source/file_player.hpp"
#include "source/music_library.hpp"
#include "source/net_source.hpp"
#include "source/soloist_link.hpp"
#include "source/station_switch.hpp"
#include "source/test_sources.hpp"

#ifndef SR_VERSION
#define SR_VERSION "unknown"
#endif

namespace {

std::atomic<bool> g_running{true};

// Off-air policy for sinks without their own: when nothing pulls, keep draining
// at real time so the station stays "live" like a real radio.
void runOffAirDrain(sr::PcmPipeline& pipe) {
  const size_t tick = pipe.outFormat().sampleRate / 100;
  std::vector<int16_t> scratch(tick * 2);
  while (g_running) {
    std::this_thread::sleep_for(std::chrono::milliseconds(10));
    if (pipe.msSinceLastPull() > 150) pipe.pull(scratch.data(), tick);
  }
}

// The name Soloist shows in the Spotify app's device list: slx.conf's "arg=-n" / "arg=NAME"
// (or "arg=--name"). Empty if it can't be told.
std::string soloistDeviceName() {
  std::string text;
  if (!sr::readFile("/data/soloist/slx.conf", text)) return "";
  std::string prev, line;
  for (size_t p = 0; p <= text.size();) {
    size_t e = text.find('\n', p);
    if (e == std::string::npos) e = text.size();
    line = text.substr(p, e - p);
    while (!line.empty() && (line.back() == '\r' || line.back() == ' ')) line.pop_back();
    p = e + 1;
    if (line.rfind("arg=", 0) != 0) continue;
    const std::string arg = line.substr(4);
    if ((prev == "-n" || prev == "--name") && !arg.empty()) return arg;
    prev = arg;
  }
  return "";
}

// Polls for <kDataDir>/quit once a second.
void runQuitWatcher() {
  const std::string path = std::string(sr::kDataDir) + "/quit";
  std::remove(path.c_str());  // a stale one from an earlier run
  while (g_running) {
    std::this_thread::sleep_for(std::chrono::seconds(1));
    if (access(path.c_str(), F_OK) == 0) {
      std::remove(path.c_str());
      sr::logf("quit file seen: stopping");
      g_running = false;
    }
  }
}

}  // namespace

int main(int argc, char** argv) {
  signal(SIGPIPE, SIG_IGN);  // dropped TCP clients must not kill the payload
  sr::ensureDir(sr::kDataDir);
  // PID file: present while running. A launcher/watchdog (tools/sr-launch) restarts us
  // if the file outlives the process (a crash); a clean stop removes it.
  struct PidFile {
    std::string path = std::string(sr::kDataDir) + "/pid";
    PidFile() {
      if (FILE* pf = std::fopen(path.c_str(), "w")) {
        std::fprintf(pf, "%d\n", int(getpid()));
        std::fclose(pf);
      }
    }
    ~PidFile() { std::remove(path.c_str()); }  // every normal exit, including errors
  } pidFile;
  sr::Config cfg = sr::Config::load(argc, argv);
  sr::logf("radio305 " SR_VERSION " starting: source=%s sink=%s", cfg.source.c_str(), cfg.sink.c_str());
#ifdef SR_PS5
  if (cfg.dns.empty() || cfg.dns == "auto") {  // the console's own DNS server
    char ip[16];
    if (sr_console_dns(ip)) {
      cfg.dns = ip;
      sr::logf("dns: %s (from the console's network settings)", ip);
    } else {
      cfg.dns.clear();
      sr::logf("dns: none in the console's network settings: set dns= in config.txt for album art");
    }
  }
#endif

  // ---- source (decides the pipeline's input rate) ----
  uint32_t inRate = 44100;  // the tone
  std::unique_ptr<sr::WavSource> wav;
  if (cfg.source == "wav") {
    wav = std::make_unique<sr::WavSource>(cfg.wav);
    std::string err;
    if (!wav->open(err)) {
      sr::notify("Radio 305: wav: " + err);
      return 1;
    }
    inRate = wav->info().rate;
    sr::logf("wav: %s, %u Hz, %u ch, %.1f s", cfg.wav.c_str(), wav->info().rate,
             wav->info().channels,
             double(wav->info().dataBytes) / (2.0 * wav->info().channels * wav->info().rate));
  } else if (cfg.source == "net") {
    inRate = sr::NetSource::kRate;
  } else if (cfg.source != "tone") {
    sr::logf("unknown source '%s' (net, tone or wav)", cfg.source.c_str());
    return 1;
  }

  // what the controls act on (set once the source runs)
  std::atomic<sr::Controllable*> target{nullptr};
  std::atomic<sr::StationSwitch*> stations{nullptr};  // music=1: Spotify + the music folders

  // ---- sink ----
  std::unique_ptr<sr::GameMemory> gameMem;
  std::unique_ptr<sr::GameKernel> gameKernel;
  std::unique_ptr<sr::PcmSink> sink;
  sr::NativeSink* native = nullptr;
  if (cfg.sink == "native") {
    // Our mixer in the game for the audio, and our station takeover for everything you see.
    gameMem = sr::makePs5GameMemory(sr::kGta6TitleId);
    if (!gameMem) {
      sr::logf("sink=native needs the PS5 build; use sink=tcp on host");
      return 1;
    }
    gameKernel = sr::makePs5GameKernel(*gameMem);
    if (!gameKernel) {
      sr::notify("Radio 305: no kernel access (load kstuff first)");
      return 1;
    }
    // The console's own table first (another game version, or a newer export), then the
    // built-in one; the sink uses the first whose live checks match the running game.
    std::vector<sr::NativeSink::SigTable> tables;
    {
      sr::SigValues file;
      if (!cfg.sigs.empty() && file.load(cfg.sigs)) {
        sr::logf("signatures: %s: %zu values, %zu live checks", cfg.sigs.c_str(), file.size(), file.checks());
        tables.push_back({cfg.sigs, std::move(file)});
      }
      sr::SigValues builtin;
      if (builtin.parse(sr::builtinSigsText()))
        tables.push_back({std::string("built-in ") + sr::builtinSigsName(), std::move(builtin)});
    }
    auto ns = std::make_unique<sr::NativeSink>(*gameMem, *gameKernel, std::move(tables), cfg.sigsUnchecked);
    native = ns.get();
    sink = std::move(ns);
    native->setVolume(cfg.volume);
    native->setBoostDb(cfg.boostDb);
    native->setTakeover(true);
    native->setSongLine(cfg.songLine);
    native->setStationHash(cfg.radioStation);
    native->setHint(cfg.wheelHint);
    native->setIcon(cfg.wheelIcon);
    native->setLiveLabel(cfg.liveLabel == 0 ? sr::WheelRefresh::Mode::Off
                         : cfg.liveLabel == 1 ? sr::WheelRefresh::Mode::Watch
                                              : sr::WheelRefresh::Mode::On);
    native->setOnInput([&target, &stations](sr::TriggerGesture::Event e) {  // the wheel's triggers on our station
      if (e == sr::TriggerGesture::Event::NextChannel) {
        if (auto* s = stations.load()) s->nextFolder();
        else sr::logf("native: L2+R2: only one input (music=0, or not source=net)");
        return;
      }
      auto* t = target.load();
      if (!t) return;
      if (e == sr::TriggerGesture::Event::Next) t->next();
      else if (e == sr::TriggerGesture::Event::Previous) t->previous();
    });
    sr::logf("native: volume %d, boost %+.1f dB (limited); station %08x", cfg.volume, cfg.boostDb, cfg.radioStation);
  } else if (cfg.sink == "tcp") {
    sink = std::make_unique<sr::TcpDebugSink>(9203, cfg.netBind);
  } else {
    sr::logf("unknown sink '%s' (native or tcp)", cfg.sink.c_str());
    return 1;
  }

  sr::PcmPipeline pipe(inRate, sink->format());
  if (!sink->start(pipe)) {
    if (!native || !native->sigsRefused())  // that one has said why already
      sr::notify("Radio 305: sink '" + std::string(sink->name()) + "' failed to start");
    return 1;
  }
  std::thread quitWatcher(runQuitWatcher);
  std::thread drain;
  if (!sink->handlesOffAir()) drain = std::thread(runOffAirDrain, std::ref(pipe));

  // Who shows the song: our station in the game; a system toast for the debug sink.
  sr::NotificationMetadataSink toast;
  std::vector<sr::MetadataSink*> meta;
  if (native) meta.push_back(native);
  else meta.push_back(&toast);

  if (!cfg.cover.empty()) {
    std::string bytes, err;
    std::vector<uint8_t> rgba;
    if (sr::readFile(cfg.cover, bytes) &&
        sr::decodeCover(reinterpret_cast<const uint8_t*>(bytes.data()), bytes.size(), rgba, err)) {
      for (auto* m : meta) m->onCoverArt(rgba);
      sr::logf("cover: %s", cfg.cover.c_str());
    } else {
      sr::logf("cover: cannot use %s %s", cfg.cover.c_str(), err.c_str());
    }
  }

  if (cfg.source == "tone") {
    sr::ToneSource tone;
    target = &tone;
    for (auto* m : meta) m->onNowPlaying({"440 Hz test tone", "radio305", "", "", "tone", 0});
    tone.run(pipe, g_running);
  } else if (cfg.source == "wav") {
    target = wav.get();
    for (auto* m : meta) m->onNowPlaying({cfg.title, cfg.artist, "", "", "wav", 0});
    wav->run(pipe, g_running);
  } else if (cfg.source == "net") {
    // Spotify is input 0; with music=1 your music folders follow (L2+R2 on the wheel switches,
    // the choice is remembered for the next start). The switch also decides what the Spotify
    // input shows when there's nothing to play.
    std::unique_ptr<sr::MusicLibrary> lib;
    std::unique_ptr<sr::FilePlayer> files;
    std::unique_ptr<sr::OnlineCovers> covers;  // before sw: its art thread may still use it while sw stops
    std::unique_ptr<sr::StationSwitch> sw;
    std::thread filesThread;
    std::vector<sr::MetadataSink*> spotifyMeta = meta;
    const std::string lastChannel = std::string(sr::kDataDir) + "/last-channel.txt";
    if (native) {
      const std::string coverPath = std::string(sr::kDataDir) + "/spotify-cover.rgba";
      std::string last;
      std::vector<uint8_t> lastCover;
      if (sr::readFile(coverPath, last) && last.size() == sr::kIconBytes) lastCover.assign(last.begin(), last.end());
      std::vector<std::string> extraRoots;
      // Legacy default (pre /data/radio305/music): keep existing songs working.
      const std::string legacyDir = "/data/vi-patch/radio";
      if (legacyDir != cfg.radioDir && access(legacyDir.c_str(), F_OK) == 0) extraRoots.push_back(legacyDir);
      for (int u = 0; u < 8; ++u) extraRoots.push_back("/mnt/usb" + std::to_string(u) + "/radio");
      lib = std::make_unique<sr::MusicLibrary>();
      lib->setRootName(cfg.localName);
      if (!cfg.music) extraRoots.clear();
      lib->scan(cfg.music ? cfg.radioDir : std::string(), extraRoots, cfg.spotifyFolder, lastCover);
      int playable = 0;
      for (size_t k = 0; k < lib->folders().size(); ++k) {
        const auto& f = lib->folders()[k];
        playable += f.spotify || !f.tracks.empty();
        sr::logf("radio: input %zu \"%s\": %s, picture %s", k, f.shown.c_str(),
                 f.spotify ? "Spotify" : (std::to_string(f.tracks.size()) + " songs").c_str(),
                 f.cover.empty() ? "none" : "yes");
      }
      sr::StationSwitch::Display show;
      show.setName = [native](const std::string& n) { native->setChannel(n); };
      show.setBoostDb = [native](float db) { native->setBoostDb(db); };
      show.folderPicture = [native](const std::vector<uint8_t>& c) { native->setFolderPicture(c); };
      show.setSkippable = [native](bool on) { native->setSkippable(on); };
      native->setChannelCount(playable);
      sr::logf("radio: %d input(s) on our station; L2+R2 switches", playable);
      files = std::make_unique<sr::FilePlayer>(*lib, [&](const sr::NowPlaying& np) {
        if (auto* s = stations.load()) s->onFileTrack(np);
      });
      sw = std::make_unique<sr::StationSwitch>(*lib, *files, pipe, meta, std::move(show),
                                               sr::StationSwitch::Gains{cfg.boostDb, cfg.musicBoostDb}, coverPath);
      const std::string device = soloistDeviceName();
      sw->setConnectHint(device.empty() ? "Pick this console in Spotify" : "In Spotify, play on \"" + device + "\"");
      spotifyMeta = {&sw->spotifyMeta()};
      filesThread = std::thread([&] { files->run(pipe, g_running); });
    }
    sr::NetSource net(uint16_t(cfg.netPort), spotifyMeta, cfg.netBind);
    std::unique_ptr<sr::SoloistLink> link;
    sr::Controllable* spotify = &net;
    if (!cfg.soloistWs.empty()) {
      // Soloist on this console: audio arrives on the net port, everything else via its API
      link = std::make_unique<sr::SoloistLink>(cfg.soloistWs, cfg.dns, cfg.caBundle, spotifyMeta);
      spotify = link.get();
      sr::logf("soloist: using its API at %s for track info and controls", cfg.soloistWs.c_str());
    }
    if (sw) {
      sw->setSpotify(spotify, &net.muted);
      if (cfg.onlineCovers) {
        if (cfg.dns.empty()) {
          sr::logf("radio: online_covers=1 needs dns= in config.txt: no online covers");
        } else {
          covers = std::make_unique<sr::OnlineCovers>(
              [dns = cfg.dns, ca = cfg.caBundle](const std::string& u, int* status) {
                sr::net::HttpOptions o;
                o.caFile = ca, o.redirects = 5, o.status = status, o.userAgent = "radio305/0.2 ( PS5 homebrew radio )";  // MusicBrainz throttles bare user agents
                return sr::net::httpGet(dns, u, o);
              },
              std::string(sr::kDataDir) + "/cover-cache",
              cfg.coverSource == "musicbrainz" ? sr::OnlineCovers::Source::MusicBrainz : sr::OnlineCovers::Source::Deezer);
          sw->setCoverLookup([&covers](const std::string& a, const std::string& t, std::vector<uint8_t>& img) {
            return covers->find(a, t, img);
          });
          sr::logf("radio: covers for local songs without one are looked up online on %s (online_covers=1)",
                   cfg.coverSource.c_str());
        }
      }
      sw->setRememberPath(lastChannel);
      sw->start(lib->startFolder(lastChannel));
      stations = sw.get();
      target = sw.get();
    } else {
      target = spotify;
    }
    net.run(pipe, g_running);
    target = nullptr;
    stations = nullptr;
    // The sink's input thread may be inside a wheel command that uses sw / files / link right
    // now: stop it (and the game side) before they go away. stop() is idempotent.
    sink->stop();
    if (filesThread.joinable()) filesThread.join();
    link.reset();
  }

  target = nullptr;
  g_running = false;
  if (quitWatcher.joinable()) quitWatcher.join();
  if (drain.joinable()) drain.join();
  sink->stop();
  sr::logf("stopped cleanly");
  return 0;
}
