// spotify-radio.elf — background payload: Spotify Connect device -> GTA VI radio.
//
// Settings: <kDataDir>/config.txt (see config.hpp); on host also --key value.
//   sink=vipatch (default): replaces VI-Patch's vi-radio.elf and plays through the
//     game's "Custom" station. Needs vi-patch.elf with "Custom radio=1" and at least
//     one audio file in /data/vi-patch/radio/ (VI-Patch won't unlock Custom without).
//   sink=tcp: raw s16le 48 kHz stereo on :9203 for listening from a PC.
//   source=tone|wav|spotify|net  (net: audio from a PC bridge, see net_source.hpp)
// Stop: create <kDataDir>/quit (e.g. upload an empty file over FTP). The payload
// deletes it and exits cleanly, releasing its ports.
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
#include "game/vipatch_layout.hpp"
#include "platform/platform.hpp"
#include "sink/sinks.hpp"
#include "game/game_kernel.hpp"
#include "game/sig_values.hpp"
#include "sink/native_sink.hpp"
#include "sink/vipatch_control.hpp"
#include "sink/vipatch_sink.hpp"
#include "source/file_player.hpp"
#include "source/music_library.hpp"
#include "source/net_source.hpp"
#include "source/soloist_link.hpp"
#include "source/station_switch.hpp"
#include "source/test_sources.hpp"
#ifdef SR_WITH_CSPOT
#include "spotify/spotify_session.hpp"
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
  const sr::Config cfg = sr::Config::load(argc, argv);
  sr::logf("spotify-radio starting: source=%s sink=%s", cfg.source.c_str(), cfg.sink.c_str());

  // ---- source (decides the pipeline's input rate) ----
  uint32_t inRate = 44100;  // cspot and the tone
  std::unique_ptr<sr::WavSource> wav;
  if (cfg.source == "wav") {
    wav = std::make_unique<sr::WavSource>(cfg.wav);
    std::string err;
    if (!wav->open(err)) {
      sr::notify("Spotify Radio: wav: " + err);
      return 1;
    }
    inRate = wav->info().rate;
    sr::logf("wav: %s, %u Hz, %u ch, %.1f s", cfg.wav.c_str(), wav->info().rate,
             wav->info().channels,
             double(wav->info().dataBytes) / (2.0 * wav->info().channels * wav->info().rate));
  } else if (cfg.source == "net") {
    inRate = sr::NetSource::kRate;
  } else if (cfg.source != "tone" && cfg.source != "spotify") {
    sr::logf("unknown source '%s'", cfg.source.c_str());
    return 1;
  }
#ifndef SR_WITH_CSPOT
  if (cfg.source == "spotify") {
    sr::notify("Spotify Radio: this build has no Spotify (cspot); set source=tone or wav");
    return 1;
  }
#endif

  // what the controls act on (set once the source runs)
  std::atomic<sr::Controllable*> target{nullptr};
  std::atomic<sr::StationSwitch*> stations{nullptr};  // music=1: Spotify + the music folders

  // ---- sink ----
  std::unique_ptr<sr::GameMemory> gameMem, nativeMem;
  std::unique_ptr<sr::GameKernel> gameKernel;
  std::unique_ptr<sr::PcmSink> sink;
  std::unique_ptr<sr::VipatchSink> vipatchMeta;  // sink=native: VI-Patch keeps the label/icon (stage 1)
  sr::VipatchSink* vipatch = nullptr;
  sr::NativeSink* native = nullptr;
  if (cfg.sink == "native") {
    // Our own mixer in the game for the audio. vipatch=1 (stage 1): VI-Patch still unlocks the
    // station and shows its name and icon, so its sink runs in metadata-only mode beside it.
    // vipatch=0: our station takeover does that part too.
    gameMem = sr::makePs5GameMemory(sr::vipatch::kTitleId);
    nativeMem = sr::makePs5GameMemory(sr::vipatch::kTitleId);
    if (!gameMem || !nativeMem) {
      sr::logf("sink=native needs the PS5 build");
      return 1;
    }
    gameKernel = sr::makePs5GameKernel(*nativeMem);
    sr::SigValues sigs;
    if (!gameKernel || !sigs.load(cfg.sigs)) {
      sr::notify("Spotify Radio: sink=native needs " + cfg.sigs + " (sigscan export)");
      return 1;
    }
    auto ns = std::make_unique<sr::NativeSink>(*nativeMem, *gameKernel, std::move(sigs));
    ns->setVolume(cfg.volume);
    ns->setBoostDb(cfg.boostDb);
    if (cfg.nativeStation != -1) {  // a sound id, or kTunedStation (-2)
      ns->setStation(cfg.nativeStation);
      if (cfg.nativeStation == sr::NativeSink::kTunedStation)
        sr::logf("native: playing on the station tuned when the mixer installs (native_station=tuned)");
      else
        sr::logf("native: playing on station sound id %d (native_station)", cfg.nativeStation);
    }
    native = ns.get();
    sink = std::move(ns);
    if (!cfg.vipatch) {  // no VI-Patch: the station takeover is ours too
      if (cfg.nativeStation != -1) {
        sr::logf("native: vipatch=0 takes over the hidden station: native_station ignored");
        native->setStation(-1);
      }
      native->setTakeover(true);
      native->setStationHash(cfg.radioStation);
      native->setHint(cfg.wheelHint);
      native->setIcon(cfg.wheelIcon);
      native->setLiveLabel(cfg.liveLabel == 0 ? sr::WheelRefresh::Mode::Off
                           : cfg.liveLabel == 1 ? sr::WheelRefresh::Mode::Watch
                                                : sr::WheelRefresh::Mode::On);
      native->setOnInput([&target, &stations](sr::TriggerGesture::Event e) {  // the wheel's triggers on our station
        if (e == sr::TriggerGesture::Event::NextChannel) {
          if (auto* s = stations.load()) s->nextFolder();
          else sr::logf("native: L2+R2: only one input (Spotify; music=0 or not sink=net)");
          return;
        }
        auto* t = target.load();
        if (!t) return;
        if (e == sr::TriggerGesture::Event::Next) t->next();
        else if (e == sr::TriggerGesture::Event::Previous) t->previous();
      });
      sr::logf("native: volume %d, boost %+.1f dB (limited); station %08x unlocked, named and labelled by us (no VI-Patch)",
               cfg.volume, cfg.boostDb, cfg.radioStation);
    } else {
      vipatchMeta = std::make_unique<sr::VipatchSink>(*gameMem);
      vipatchMeta->setAudio(false);
      if (cfg.nativeStation == -1) {  // Custom: VI-Patch unlocks it, so it must hook slot 0 before us
        auto* vp = vipatchMeta.get();
        native->setInstallGate([vp]() -> const char* {
          return vp->ringReady() ? nullptr : "waiting for VI-Patch's radio inject (it must hook the wave player first)";
        });
      }
      vipatchMeta->setVolume(cfg.volume);
      vipatch = vipatchMeta.get();
      sr::logf("native: volume %d, boost %+.1f dB (limited); label/icon via VI-Patch", cfg.volume, cfg.boostDb);
    }
  } else if (cfg.sink == "vipatch") {
    gameMem = sr::makePs5GameMemory(sr::vipatch::kTitleId);
    if (!gameMem) {
      sr::logf("sink=vipatch needs the PS5 build; use sink=tcp on host");
      return 1;
    }
    auto vs = std::make_unique<sr::VipatchSink>(*gameMem);
    vs->setVolume(cfg.volume);
    vs->setBoostDb(cfg.boostDb);
    vs->setRadioDiag(cfg.radioDiag);
    sr::logf("vi-patch: volume %d, boost %+.1f dB (limited)", cfg.volume, cfg.boostDb);
    vipatch = vs.get();
    sink = std::move(vs);
  } else if (cfg.sink == "tcp") {
    sink = std::make_unique<sr::TcpDebugSink>();
  } else {
    sr::logf("unknown sink '%s'", cfg.sink.c_str());
    return 1;
  }

  sr::PcmPipeline pipe(inRate, sink->format());
  if (vipatchMeta) vipatchMeta->start(pipe);  // metadata only: it never pulls
  if (!sink->start(pipe)) {
    sr::notify("Spotify Radio: sink '" + std::string(sink->name()) + "' failed to start");
    return 1;
  }

  // ---- controls from VI-Patch (R2/L2 on the wheel, Radio On/Off, volume) ----
  sr::VipatchControl control;
  if (vipatch) {
    sr::VipatchControl::Handlers h;
    h.next = [&] { if (auto* t = target.load()) t->next(); };
    h.prev = [&] { if (auto* t = target.load()) t->previous(); };
    h.setPaused = [&](bool p) {
      vipatch->setGateOpen(!p);
      if (native) native->setGateOpen(!p);
      if (auto* t = target.load()) t->setPaused(p);
    };
    h.setVolume = [&](int v) {
      vipatch->setVolume(v);
      if (native) native->setVolume(v);
    };
    h.status = [&] {
      const bool off = native ? native->offAir() : vipatch->offAir();
      return std::string(off ? "paused" : "playing") + " 1/1 vol " +
             std::to_string(vipatch->volume()) + " mode always Spotify";
    };
    h.folder = [&](int k) {
      if (auto* s = stations.load()) s->selectFolder(k);
    };
    if (!control.start(std::move(h))) {
      sr::notify("Spotify Radio: could not take over VI-Patch's radio player ports");
      sink->stop();
      return 1;
    }
  }
  std::thread quitWatcher(runQuitWatcher);
  std::thread drain;
  if (!sink->handlesOffAir()) drain = std::thread(runOffAirDrain, std::ref(pipe));

  sr::NotificationMetadataSink toast;
  std::vector<sr::MetadataSink*> meta;
  if (!(native && !vipatch)) meta.push_back(&toast);  // our own station shows the song in the wheel: no toasts
  if (vipatch) meta.push_back(vipatch);
  if (native && !vipatch) meta.push_back(native);  // vipatch=0: the song goes into our station's name

  if (cfg.source != "spotify" && !cfg.cover.empty()) {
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
    for (auto* m : meta) m->onNowPlaying({"440 Hz test tone", "spotify-radio", "", "", "tone", 0});
    tone.run(pipe, g_running);
  } else if (cfg.source == "wav") {
    target = wav.get();
    for (auto* m : meta) m->onNowPlaying({cfg.title, cfg.artist, "", "", "wav", 0});
    wav->run(pipe, g_running);
  } else if (cfg.source == "net") {
    // music=1: Spotify is channel 0, the music folders follow. With VI-Patch: on its Custom
    // radio (we write folders.txt as VI-Patch's player would; L3 switches). Without it
    // (sink=native vipatch=0): on our station, L2+R2 switches, the choice is remembered.
    std::unique_ptr<sr::MusicLibrary> lib;
    std::unique_ptr<sr::FilePlayer> files;
    std::unique_ptr<sr::OnlineCovers> covers;  // before sw: its art thread may still use it while sw stops
    std::unique_ptr<sr::StationSwitch> sw;
    std::thread filesThread;
    std::vector<sr::MetadataSink*> spotifyMeta = meta;
    const bool ownChannels = native && !vipatch;
    const std::string lastChannel = std::string(sr::kDataDir) + "/last-channel.txt";
    if (cfg.music && (vipatch || ownChannels)) {
      const std::string coverPath = std::string(sr::kDataDir) + "/spotify-cover.rgba";
      std::string last;
      std::vector<uint8_t> lastCover;
      if (sr::readFile(coverPath, last) && last.size() == sr::kIconBytes) lastCover.assign(last.begin(), last.end());
      std::vector<std::string> usb;
      for (int u = 0; u < 8; ++u) usb.push_back("/mnt/usb" + std::to_string(u) + "/radio");
      lib = std::make_unique<sr::MusicLibrary>();
      if (ownChannels) lib->setRootName(cfg.localName);
      lib->scan(cfg.radioDir, usb, cfg.spotifyFolder, lastCover);
      for (size_t k = 0; k < lib->folders().size(); ++k) {
        const auto& f = lib->folders()[k];
        sr::logf("radio: folder %zu \"%s\": %s, picture %s", k, f.shown.c_str(),
                 f.spotify ? "Spotify" : (std::to_string(f.tracks.size()) + " songs").c_str(),
                 f.cover.empty() ? "VI icon" : "yes");
      }
      std::string err;
      if (vipatch && !lib->writeForVipatch(err)) sr::logf("radio: %s", err.c_str());
      sr::StationSwitch::Display show;
      if (vipatch) {
        show.setName = [vipatch](const std::string& n) { vipatch->setStation(n); };
        show.setBoostDb = [vipatch](float db) { vipatch->setBoostDb(db); };
        show.folderPicture = [vipatch](const std::vector<uint8_t>&) { vipatch->clearCover(); };  // VI-Patch shows it
      } else {
        show.setName = [native](const std::string& n) { native->setChannel(n); };
        show.setBoostDb = [native](float db) { native->setBoostDb(db); };
        show.folderPicture = [native](const std::vector<uint8_t>& c) { native->setFolderPicture(c); };
        int playable = 0;
        for (const auto& f : lib->folders()) playable += f.spotify || !f.tracks.empty();
        native->setChannelCount(playable);
        sr::logf("radio: %d channel(s) on our station; L2+R2 switches", playable);
      }
      files = std::make_unique<sr::FilePlayer>(*lib, [&](const sr::NowPlaying& np) {
        if (auto* s = stations.load()) s->onFileTrack(np);
      });
      sw = std::make_unique<sr::StationSwitch>(*lib, *files, pipe, meta, std::move(show),
                                               sr::StationSwitch::Gains{cfg.boostDb, cfg.musicBoostDb}, coverPath);
      spotifyMeta = {&sw->spotifyMeta()};
      filesThread = std::thread([&] { files->run(pipe, g_running); });
    }
    sr::NetSource net(uint16_t(cfg.netPort), spotifyMeta);
    std::unique_ptr<sr::SoloistLink> link;
    sr::Controllable* spotify = &net;
    if (!cfg.soloistWs.empty()) {
      // Soloist on this console: audio arrives on the net port, everything else via its API
      link = std::make_unique<sr::SoloistLink>(cfg.soloistWs, cfg.dns, spotifyMeta);
      spotify = link.get();
      sr::logf("soloist: using its API at %s for track info and controls", cfg.soloistWs.c_str());
    }
    if (sw) {
      sw->setSpotify(spotify, &net.muted);
      if (ownChannels && cfg.onlineCovers) {
        if (cfg.dns.empty()) {
          sr::logf("radio: online_covers=1 needs dns= in config.txt: no online covers");
        } else {
          covers = std::make_unique<sr::OnlineCovers>(
              [dns = cfg.dns, ca = cfg.caBundle](const std::string& u, int* status) {
                sr::net::HttpOptions o;
                o.caFile = ca, o.redirects = 5, o.status = status, o.userAgent = "spotify-radio/1.0 ( PS5 homebrew radio )";  // MusicBrainz throttles bare user agents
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
      if (ownChannels) {
        sw->setRememberPath(lastChannel);
        sw->start(lib->startFolder(lastChannel));
      } else {
        sw->start(lib->startFolder());
      }
      stations = sw.get();
      // A new game starts on VI-Patch's last-folder.txt choice: follow it.
      if (vipatch)
        vipatch->setOnRingReady([&] {
          if (auto* s = stations.load()) s->selectFolder(lib->startFolder());
        });
      target = sw.get();
    } else {
      target = spotify;
    }
    net.run(pipe, g_running);
    target = nullptr;
    stations = nullptr;
    if (vipatch) vipatch->setOnRingReady(nullptr);
    if (filesThread.joinable()) filesThread.join();
    link.reset();
  } else {
#ifdef SR_WITH_CSPOT
    sr::SessionConfig scfg;
    scfg.deviceName = cfg.deviceName;
    scfg.debug = cfg.debug;
    int backoff = 2;
    while (g_running) {
      sr::SpotifySession s(scfg, pipe, meta);
      target = &s;
      std::thread stopper([&] {  // run() blocks: forward the quit to it
        while (g_running && target.load() == &s) std::this_thread::sleep_for(std::chrono::milliseconds(200));
        s.stop();
      });
      bool ok = false;
      try {
        ok = s.run();
      } catch (const std::exception& e) {  // cspot reports network errors by throwing
        sr::logf("spotify: session error: %s", e.what());
      }
      target = nullptr;
      stopper.join();
      if (ok) backoff = 2;
      sr::logf("session ended; reconnecting in %ds", backoff);
      std::this_thread::sleep_for(std::chrono::seconds(backoff));
      backoff = std::min(backoff * 2, 60);
    }
#endif
  }

  target = nullptr;
  g_running = false;
  if (quitWatcher.joinable()) quitWatcher.join();
  if (drain.joinable()) drain.join();
  control.stop();
  sink->stop();
  if (vipatchMeta) vipatchMeta->stop();
  sr::logf("stopped cleanly");
  return 0;
}
