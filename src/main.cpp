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
#include <cmath>
#include <functional>
#include <limits>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "art/cover_art.hpp"
#include "art/online_cover.hpp"
#include "net/http.hpp"
#include "audio/pcm_pipeline.hpp"
#include "config.hpp"
#include "game/game_memory.hpp"
#include "health_snapshot.hpp"
#include "heartbeat.hpp"
#include "shutdown_deadline.hpp"
#include "platform/platform.hpp"
#ifdef SR_PS5
#include "platform/ps5_dns.h"
#endif
#include "sink/sinks.hpp"
#include "game/game_kernel.hpp"
#include "game/sig_values.hpp"
#include "sink/native_sink.hpp"
#ifdef SR_WITH_TLS
#include "source/airplay_source.hpp"
#endif
#include "source/dlna_source.hpp"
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

// Per-run pid/stop-intent cleanup (replaces the old unconditional PidFile RAII).
// Constructed only after sr::beginRun succeeds, and declared in main() right
// after the ShutdownDeadline: destruction is reverse-order, so every other
// local in main is destroyed first, then this runs -- removing this run's
// files only (a newer run's pid/intent are left untouched) -- and only then
// is the deadline stopped/joined. The deadline's own destructor (declared
// before this guard, so destroyed after it) stops it again, which is
// idempotent. On the deadline-expiry path _exit(124) runs no destructors at
// all, so the matching pid + intent stay in place for sr-launch, as intended.
struct RunFilesGuard {
  RunFilesGuard(std::string pidPath, std::string intentPath, const sr::RunIdentity& run,
                sr::ShutdownDeadline& deadline)
      : pidPath(std::move(pidPath)), intentPath(std::move(intentPath)), run(run), deadline(deadline) {}
  ~RunFilesGuard() {
    try {
      sr::clearRunFiles(pidPath, intentPath, run);
    } catch (...) {
      // A destructor must not throw; leftovers stay for sr-launch to judge
      // (matching pid+intent reads as a deliberate stop, anything else not).
    }
    deadline.stop();
  }
  std::string pidPath;
  std::string intentPath;
  sr::RunIdentity run;
  sr::ShutdownDeadline& deadline;
};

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

// Polls for <kDataDir>/quit once a second. On a user quit the order is the
// contract with sr-launch: arm the shutdown deadline and clear g_running
// FIRST (cleanup starts now, bounded), THEN publish this run's pid+token
// stop-intent, and only on successful publication consume (delete) the quit
// file. Logging comes last, and nothing touches the filesystem (beyond
// observing the quit file) or the log before arming has been attempted. The
// identity is taken by value: this thread may still be publishing while
// main's per-source objects destruct.
void runQuitWatcher(sr::ShutdownDeadline& shutdownDeadline, sr::RunIdentity run) {
  const std::string path = std::string(sr::kDataDir) + "/quit";
  std::remove(path.c_str());  // a stale one from an earlier run
  while (g_running) {
    std::this_thread::sleep_for(std::chrono::seconds(1));
    const bool quit = access(path.c_str(), F_OK) == 0;
    if (!quit) {
      // Housekeeping runs only with no quit file pending. Every quit path below sets
      // g_running to false, so this loop ends there: quit always stays first.
      // The bounded sink-log drain also lives here so that on the quit path no log
      // mutex or filesystem I/O can delay arming the shutdown deadline; pending
      // sink entries are drained by the final flushSinkLogs(64) after joins.
      sr::flushSinkLogs(16);
      const std::string dataDir = sr::kDataDir;
      const uint64_t nowMs = sr::monotonicNowMs();
      sr::tickDebugTtl(nowMs);
      sr::pollDebugTtlFile(dataDir + "/debug.txt", nowMs);
      sr::flushPendingIncidentDump(dataDir);
      continue;
    }
    if (!shutdownDeadline.arm()) {
      // Prestarted at startup, so this should be unreachable; fail safe
      // rather than publish an intent no deadline backs: still stop (the
      // user asked to), leave the quit file, and say so once, last.
      g_running = false;
      sr::logf("quit file seen but the shutdown deadline could not be armed: stopping without a stop-intent");
      continue;
    }
    g_running = false;
    if (!sr::publishStopIntent(sr::kStopIntentPath, run)) {
      // Not consumed and not published: a wedged cleanup then expires as
      // _exit(124) with a retained pid but no intent, i.e. a crash to
      // sr-launch (bounded restarts), never a silent legacy fallback.
      sr::logf("quit file seen but publishing the stop-intent failed: stopping (quit file left in place)");
      continue;
    }
    std::remove(path.c_str());
    sr::logf("quit file seen: stopping");
  }
}

}  // namespace

int main(int argc, char** argv) {
  signal(SIGPIPE, SIG_IGN);  // dropped TCP clients must not kill the payload
  // No SIGINT/SIGTERM handler arms the deadline: ShutdownDeadline::arm() locks
  // a mutex/condition_variable, so it is not async-signal-safe. Signal
  // behaviour is unchanged (default termination, no stop-intent).
  //
  // Prestarted here, before anything else can fail: the quit watcher must be
  // able to arm it without spawning a thread on the shutdown path. Declared
  // first on purpose -- main's locals destruct in reverse order, so this
  // outlives (and its budget therefore covers) every destructor below it,
  // and RunFilesGuard, declared next, destructs just before it.
  sr::ShutdownDeadline shutdownDeadline;
  if (!shutdownDeadline.start()) {
    // No fallback to running without a deadline (and no legacy pid file):
    // a payload sr-launch cannot supervise as intended must not come up.
    sr::logf("cannot start the shutdown deadline thread: not starting");
    return 1;
  }
  sr::ensureDir(sr::kDataDir);
  // PID file: present while running, "<pid> <per-run token>" via
  // sr::beginRun (which first drops any stale stop-intent, so an earlier
  // run's intent can never match this run's pid file). A launcher/watchdog
  // (tools/sr-launch) restarts us if a pid file outlives the process with no
  // matching stop-intent (a crash); a clean stop removes both files.
  const std::string pidPath = std::string(sr::kDataDir) + "/pid";
  sr::RunIdentity runIdentity{};
  if (!sr::beginRun(pidPath, sr::kStopIntentPath, runIdentity)) {
    // Randomness or pid-file publication failed. Deliberately no legacy
    // PID-only fallback (deadline exits would be misread by sr-launch):
    // refuse to start, as the errors below do, instead of running on with
    // semantics sr-launch no longer intends for this build.
    sr::logf("cannot publish the per-run pid file (randomness or filesystem): not starting");
    return 1;
  }
  // Every log line carries the first 8 chars of this run's token (a tag, not a secret: the
  // full token stays in the pid and intent files only).
  sr::setLogRunToken(std::string_view(runIdentity.token).substr(0, 8));
  // Removes this run's pid/intent on every normal exit (including the
  // startup errors below, as the old PidFile RAII did), then stops the
  // deadline. The deadline is armed, and an intent published, only by the
  // quit watcher, so those error exits are never a deliberate deadline stop.
  RunFilesGuard runFiles(pidPath, sr::kStopIntentPath, runIdentity, shutdownDeadline);
  const std::string cfgPath = std::string(sr::kDataDir) + "/config.txt";  // the file Config::load reads
  sr::Config cfg = sr::Config::load(argc, argv);
  sr::logf("radio305 " SR_VERSION " starting: source=%s sink=%s", cfg.source.c_str(), cfg.sink.c_str());
  // Progress heartbeat for sr-launch: bumped from the sink thread's completed step() only
  // (see heartbeat.hpp). Only the native sink pulses the counter, so only start the writer
  // when we're the console payload sr-launch supervises; sink=tcp (host debug) would stale.
  const bool startHeartbeat = cfg.sink == "native";
#ifdef SR_PS5
  if (cfg.dns.empty() || cfg.dns == "auto") {  // the console's own DNS server
    char ip[16];
    if (sr_console_dns(ip)) {
      cfg.dns = ip;
      sr::logf("dns: configured (from the console's network settings)");  // the address stays out of the log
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
    std::vector<std::string> titleIds;
    if (!cfg.titleId.empty()) {
      titleIds.push_back(cfg.titleId);
    } else {
      for (const char* id : sr::kGta6TitleIds) titleIds.push_back(id);
    }
    gameMem = sr::makePs5GameMemory(std::move(titleIds));
    if (!gameMem) {
      sr::logf("sink=native needs the PS5 build; use sink=tcp on host");
      return 1;
    }
    gameKernel = sr::makePs5GameKernel(*gameMem);
    if (!gameKernel) {
      sr::notify("Radio 305: no kernel access (load kstuff first)");
      return 1;
    }
    // The console's own table first (another game version, or a newer export), then every
    // built-in one; the sink uses the first whose live checks match the running game.
    std::vector<sr::NativeSink::SigTable> tables;
    {
      sr::SigValues file;
      if (!cfg.sigs.empty() && file.load(cfg.sigs)) {
        sr::logf("signatures: %s: %zu values, %zu live checks", cfg.sigs.c_str(), file.size(), file.checks());
        tables.push_back({cfg.sigs, std::move(file), "", false, false});
      }
      for (const auto& b : sr::builtinSigTables()) {
        sr::SigValues builtin;
        if (!b.text || !builtin.parse(b.text)) continue;
        tables.push_back({std::string("built-in ") + (b.name ? b.name : ""), std::move(builtin),
                          b.titleId ? b.titleId : "", true, b.audited});
      }
    }
    auto ns = std::make_unique<sr::NativeSink>(*gameMem, *gameKernel, std::move(tables), cfg.sigsUnchecked);
    native = ns.get();
    sink = std::move(ns);
    native->setVolume(cfg.volume);
    native->setBoostDb(cfg.boostDb);
    native->setTakeover(true);
    native->setSongLine(cfg.songLine);
    native->setStationHash(cfg.radioStation);
    native->setHintMode(cfg.wheelHint);
    native->setIcon(cfg.wheelIcon);
    native->setLiveLabel(cfg.liveLabel == 0 ? sr::WheelRefresh::Mode::Off
                         : cfg.liveLabel == 1 ? sr::WheelRefresh::Mode::Watch
                                              : sr::WheelRefresh::Mode::On);
    native->setSettingsMenu(cfg.settingsMenu);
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
      else if (e == sr::TriggerGesture::Event::TogglePause) t->togglePaused();
    });
    // Off the audio thread (~500 ms): finish any station change that was waiting on game data.
    native->setOnTick([&stations] {
      if (auto* s = stations.load()) s->reconcilePending();
    });
    sr::logf("native: volume %d, boost %+.1f dB (limited); station %08x", cfg.volume, cfg.boostDb, cfg.radioStation);
  } else if (cfg.sink == "tcp") {
    sink = std::make_unique<sr::TcpDebugSink>(9203, cfg.netBind);
  } else {
    sr::logf("unknown sink '%s' (native or tcp)", cfg.sink.c_str());
    return 1;
  }

  if (startHeartbeat && !sr::startHeartbeatWriter(std::string(sr::kDataDir) + "/heartbeat")) {
    sr::logf("cannot start heartbeat writer: not starting");
    return 1;
  }
  // Start the health snapshot writer BEFORE the sink thread exists: NativeSink::step
  // calls noteSink from its own thread, and HealthSnapshotWriter::start() replaces its
  // state_ shared_ptr; producers use the active_ raw pointer, so a producer that started
  // before start() would read a dangling pointer. Starting it here eliminates that race.
  if (native) {
    if (!sr::startHealthSnapshotWriter(std::string(sr::kDataDir) + "/health.txt", std::chrono::seconds(60),
                                        cfg.healthTracks))
      sr::logf("health: cannot start the snapshot writer");
  }
  sr::PcmPipeline pipe(inRate, sink->format());
  if (!sink->start(pipe)) {
    if (!native || !native->sigsRefused())  // that one has said why already
      sr::notify("Radio 305: sink '" + std::string(sink->name()) + "' failed to start");
    return 1;
  }
  std::thread quitWatcher(runQuitWatcher, std::ref(shutdownDeadline), runIdentity);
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
    // Shared, not unique: the cover lookup below captures it by value, so the art thread's copy
    // stays alive for the lookup call even if this handle is cleared/replaced at runtime.
    std::shared_ptr<sr::OnlineCovers> covers;  // before sw: its art thread may still use it while sw stops
    std::unique_ptr<sr::StationSwitch> sw;
    // DLNA lives only while its input is on: dlnaMu serializes the settings worker's live
    // start/stop against shutdown, dlnaSrc is null while off (no sockets, no threads), and
    // dlnaActiveFlag mirrors StationSwitch's setActive call for the current folder.
    std::mutex dlnaMu;
    std::unique_ptr<sr::DlnaSource> dlnaSrc;
    std::atomic<bool> dlnaActiveFlag{false};
    bool dlnaFolderAdded = true;  // native path: whether the DLNA folder made it into lib
    // Wired to StationSwitch (or the toast fallback) by startDlna() via
    // setCallbacks(), which replays the current status/cover with no live callback
    // interleaving between the two.
    sr::DlnaSource::StatusFn dlnaOnStatus = [&stations, &meta, native](const sr::DlnaStatus& st) {
      if (auto* s = stations.load()) {
        sr::StationSwitch::DlnaInfo info;
        info.playing = st.state == sr::DlnaState::Playing;
        info.paused = st.state == sr::DlnaState::Paused;
        info.title = st.title;
        info.artist = st.artist;
        s->onDlnaState(info);
      } else if (!native && st.state == sr::DlnaState::Playing) {
        for (auto* m : meta) m->onNowPlaying({st.title, st.artist, st.album, "", "dlna", 0});
      }
    };
    sr::DlnaSource::CoverFn dlnaOnCover = [&stations](const std::vector<uint8_t>& rgba) {
      if (auto* s = stations.load()) s->onDlnaCover(rgba);
    };
    // Live DLNA start/stop, serialized by dlnaMu: called at startup (only when cfg.dlna is
    // set, so dlna=0 at boot runs zero DLNA sockets and threads), from the settings worker
    // when the DLNA input row toggles, and at shutdown after sink->stop() has joined that
    // worker, so no toggle can race the teardown.
    auto startDlna = [&]() -> bool {
      std::lock_guard<std::mutex> lock(dlnaMu);
      if (dlnaSrc) return true;  // already running
      if (!dlnaFolderAdded) return false;
      sr::DlnaConfig dc;
      dc.friendlyName = cfg.dlnaName;
      dc.httpPort = cfg.dlnaPort;
      dc.bindAddress = cfg.dlnaBind;
      dc.enableSsdp = true;
      auto created = std::make_unique<sr::DlnaSource>(dc, pipe, sr::DlnaSource::StatusFn{},
                                                      sr::DlnaSource::CoverFn{});
      if (!created->start()) {
        sr::logf("dlna: failed to start on port %d; DLNA input disabled", cfg.dlnaPort);
        sr::healthSnapshot().noteWarn(sr::Component::Dlna);
        return false;
      }
      dlnaSrc = std::move(created);
      dlnaActiveFlag.store(false);
      dlnaSrc->setCallbacks(dlnaOnStatus, dlnaOnCover);
      if (sw) {
        sr::DlnaSource* raw = dlnaSrc.get();
        sw->setDlna(raw,
                    [raw, &dlnaActiveFlag](bool on) {
                      dlnaActiveFlag.store(on);
                      raw->setActive(on);
                    },
                    cfg.dlnaName.empty() ? "DLNA" : cfg.dlnaName);
      } else {
        dlnaActiveFlag.store(true);
        dlnaSrc->setActive(true);
      }
      return true;
    };
    // switching=false at process shutdown (after sink->stop()): do not disable the
    // DLNA input, which would switch the active folder after the sink has stopped;
    // just unbind it and stop the source. Live settings toggles pass switching=true.
    auto stopDlna = [&](bool switching = true) {
      std::lock_guard<std::mutex> lock(dlnaMu);
      if (sw) {
        if (switching) sw->setInputEnabled(sr::FolderKind::Dlna, false);
        sw->setDlna(nullptr, nullptr);
      }
      dlnaActiveFlag.store(false);
      if (dlnaSrc) {
        dlnaSrc->stop();
        dlnaSrc.reset();
      }
    };
    // AirPlay mirrors DLNA above: airplayMu serializes the settings worker's live
    // start/stop against shutdown, and airplaySrc is null while off (no sockets,
    // no threads). airplayActiveFlag mirrors StationSwitch's setActive call for
    // the current folder. The receiver itself needs TLS (its crypto), so its use
    // is guarded by SR_WITH_TLS and a build without TLS just leaves the input off.
    std::mutex airplayMu;
#ifdef SR_WITH_TLS
    std::unique_ptr<sr::AirPlaySource> airplaySrc;
#endif
    std::atomic<bool> airplayActiveFlag{false};
    bool airplayFolderAdded = true;  // native path: whether the AirPlay folder made it into lib
#ifdef SR_WITH_TLS
    sr::AirPlaySource::StatusFn airplayOnStatus = [&stations, &meta, native](const sr::AirPlayStatus& st) {
      if (auto* s = stations.load()) {
        sr::StationSwitch::AirPlayInfo info;
        info.connected = st.connected;
        info.playing = st.playing;
        info.paused = st.paused;
        info.canSkip = st.canSkip;
        info.title = st.title;
        info.artist = st.artist;
        info.album = st.album;
        s->onAirPlayState(info);
      } else if (!native && st.playing) {
        for (auto* m : meta) m->onNowPlaying({st.title, st.artist, st.album, "", "airplay", 0});
      }
    };
    sr::AirPlaySource::CoverFn airplayOnCover = [&stations](const std::vector<uint8_t>& rgba) {
      if (auto* s = stations.load()) s->onAirPlayCover(rgba);
    };
#endif
    // Live AirPlay start/stop, serialized by airplayMu: called at startup (only
    // when cfg.airplay is set, so airplay=0 at boot runs zero AirPlay sockets and
    // threads), from the settings worker when the AirPlay input row toggles, and
    // at shutdown after sink->stop() has joined that worker.
    auto startAirPlay = [&]() -> bool {
      std::lock_guard<std::mutex> lock(airplayMu);
      if (!airplayFolderAdded) return false;
#ifdef SR_WITH_TLS
      if (airplaySrc) return true;  // already running
      sr::AirPlayConfig ac;
      ac.friendlyName = cfg.airplayName;
      ac.rtspPort = cfg.airplayPort;
      ac.bindAddress = cfg.airplayBind;
      ac.advertiseMdns = true;
      auto created = std::make_unique<sr::AirPlaySource>(ac, pipe, sr::AirPlaySource::StatusFn{},
                                                         sr::AirPlaySource::CoverFn{});
      if (!created->start()) {
        sr::logf("airplay: failed to start on port %u; AirPlay input disabled", unsigned(cfg.airplayPort));
        sr::healthSnapshot().noteWarn(sr::Component::AirPlay);
        return false;
      }
      airplaySrc = std::move(created);
      airplayActiveFlag.store(false);
      airplaySrc->setCallbacks(airplayOnStatus, airplayOnCover);
      if (sw) {
        sr::AirPlaySource* raw = airplaySrc.get();
        // raw is the receiver's controls too (next, previous, pause go to the sender over DACP).
        sw->setAirPlay(
            raw,
            [raw, &airplayActiveFlag](bool on) {
              airplayActiveFlag.store(on);
              raw->setActive(on);
            },
            cfg.airplayName.empty() ? "AirPlay" : cfg.airplayName);
      } else {
        airplayActiveFlag.store(true);
        airplaySrc->setActive(true);
      }
      return true;
#else
      sr::logf("airplay: this build has no TLS, so the AirPlay input is unavailable");
      return false;
#endif
    };
    // switching=false at process shutdown (after sink->stop()): do not disable
    // the AirPlay input, which would switch the active folder after the sink has
    // stopped; just unbind it and stop the receiver. Live toggles pass true.
    auto stopAirPlay = [&](bool switching = true) {
      std::lock_guard<std::mutex> lock(airplayMu);
      if (sw) {
        if (switching) sw->setInputEnabled(sr::FolderKind::AirPlay, false);
        sw->setAirPlay(nullptr, nullptr);  // unbind before the receiver is stopped and destroyed
      }
      airplayActiveFlag.store(false);
#ifdef SR_WITH_TLS
      if (airplaySrc) {
        airplaySrc->stop();
        airplaySrc.reset();
      }
#endif
    };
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
      // Always scan, even with music=0 at boot: enabling the Local input in Settings must
      // work live, with the folders already known (sw->setInputEnabled gates entry).
      lib->scan(cfg.radioDir, extraRoots, cfg.spotifyFolder, lastCover);
      dlnaFolderAdded = lib->addDlnaFolder(cfg.dlnaName.empty() ? "DLNA" : cfg.dlnaName);
      if (!dlnaFolderAdded) {
        sr::logf("dlna: cannot add the DLNA folder (duplicate DLNA folder, shown-name collision, "
                 "or folder limit reached): DLNA input disabled");
      }
      airplayFolderAdded = lib->addAirPlayFolder("AirPlay");
      if (!airplayFolderAdded) {
        sr::logf("airplay: cannot add the AirPlay folder (duplicate AirPlay folder, shown-name collision, "
                 "or folder limit reached): AirPlay input disabled");
      }
      int playable = 0;
      for (size_t k = 0; k < lib->folders().size(); ++k) {
        const auto& f = lib->folders()[k];
        playable += f.isSpotify() || f.isDlna() || f.isAirPlay() || !f.tracks.empty();
        sr::logf("radio: input %zu \"%s\": %s, picture %s", k, f.shown.c_str(),
                 f.isSpotify()  ? "Spotify"
                 : f.isDlna()   ? "DLNA"
                 : f.isAirPlay() ? "AirPlay"
                                 : (std::to_string(f.tracks.size()) + " songs").c_str(),
                 f.cover.empty() ? "none" : "yes");
      }
      sr::StationSwitch::Display show;
      show.setName = [native, &cfg, &dlnaActiveFlag, &airplayActiveFlag](const std::string& n) {
        native->setChannel(n);
        // health.txt input=: the display name alone cannot tell the default DLNA
        // folder ("Radio 305") from silent idle, so the active flags decide first.
        std::string base = n;
        static constexpr const char kPaused[] = " (paused)";
        constexpr size_t kPausedLen = sizeof(kPaused) - 1;
        if (base.size() > kPausedLen && base.compare(base.size() - kPausedLen, kPausedLen, kPaused) == 0)
          base.resize(base.size() - kPausedLen);
        sr::healthSnapshot().noteInput(dlnaActiveFlag.load()      ? "dlna"
                                       : airplayActiveFlag.load() ? "airplay"
                                       : base == cfg.spotifyFolder ? "spotify"
                                                                   : "local");
      };
      show.setBoostDb = [native](float db) { native->setBoostDb(db); };
      show.folderPicture = [native](const std::vector<uint8_t>& c) { native->setFolderPicture(c); };
      show.setSkippable = [native](bool on) { native->setSkippable(on); };
      show.setControlsFn = [native](bool skippable, sr::PauseAction pause) {
        native->setControls(skippable, pause);
      };
      sr::logf("radio: %d input(s) on our station; L2+R2 switches", playable);
      files = std::make_unique<sr::FilePlayer>(*lib, sr::FilePlayer::TrackFn{});
      files->setOnTrackFolder([&stations](int folder, const sr::NowPlaying& np) {
        if (auto* s = stations.load()) s->onFileTrack(np, folder);
      });
      sw = std::make_unique<sr::StationSwitch>(*lib, *files, pipe, meta, std::move(show),
                                               sr::StationSwitch::Gains{cfg.boostDb, cfg.musicBoostDb, cfg.airplayBoostDb},
                                               coverPath);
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
      link->setAudioWatch(&net, &net.muted);  // silent-but-alive hang detection
      sr::logf("soloist: using its API at %s for track info and controls", cfg.soloistWs.c_str());
    }
    // The gains the settings menu shows, mirrored here: the sink thread reads them in its
    // readLive callback; onChanged (on the settings worker thread, never the sink thread)
    // writes them per masked field. At this scope (not inside the if (sw) block below) so
    // they outlive every callback: sink->stop() further down joins the sink and settings
    // threads before sw, covers or these go out of scope at the block end.
    std::mutex settingsMu;
    int settingsBoostDb = int(std::lround(cfg.boostDb));
    int settingsMusicBoostDb = int(std::lround(cfg.musicBoostDb));
    int settingsAirPlayBoostDb = int(std::lround(cfg.airplayBoostDb));
    if (sw) {
      sw->setSpotify(spotify, &net.muted);
      stations = sw.get();
      // The boot enables, before start(): the folders are scanned and the DLNA and AirPlay
      // folders added regardless, so toggling an input on in Settings works live later.
      sw->setInputEnabled(sr::FolderKind::Files, cfg.music);
      sw->setInputEnabled(sr::FolderKind::Spotify, cfg.spotify);
      sw->setInputEnabled(sr::FolderKind::Dlna, cfg.dlna);
      if (cfg.dlna && !startDlna()) sw->setInputEnabled(sr::FolderKind::Dlna, false);
      sw->setInputEnabled(sr::FolderKind::AirPlay, cfg.airplay);
      if (cfg.airplay && !startAirPlay()) sw->setInputEnabled(sr::FolderKind::AirPlay, false);
      // Always construct OnlineCovers when DNS is available, even with online_covers=0 at
      // boot (initial source None then): the settings row switches None / Deezer /
      // MusicBrainz live on this same object, with no restart.
      if (cfg.dns.empty()) {
        sr::logf("radio: online covers need dns= in config.txt: no online covers");
      } else {
        const sr::OnlineCovers::Source coverInitial =
            !cfg.onlineCovers ? sr::OnlineCovers::Source::None
            : cfg.coverSource == "musicbrainz" ? sr::OnlineCovers::Source::MusicBrainz
                                               : sr::OnlineCovers::Source::Deezer;
        covers = std::make_shared<sr::OnlineCovers>(
            [dns = cfg.dns, ca = cfg.caBundle](const std::string& u, int* status) {
              sr::net::HttpOptions o;
              o.caFile = ca, o.redirects = 5, o.status = status, o.userAgent = "radio305/0.2 ( PS5 homebrew radio )";  // MusicBrainz throttles bare user agents
              return sr::net::httpGet(dns, u, o);
            },
            std::string(sr::kDataDir) + "/cover-cache", coverInitial);
        sw->setCoverLookup([covers](const std::string& a, const std::string& t, std::vector<uint8_t>& img) {
          return covers && covers->find(a, t, img);
        });
        if (coverInitial != sr::OnlineCovers::Source::None)
          sr::logf("radio: covers for local songs without one are looked up online on %s (online_covers=1)",
                   cfg.coverSource.c_str());
      }
      sw->setRememberPath(lastChannel);
      if (native) native->setMultiInput(sw->enabledFolderCount() > 1);
      sw->start(lib->startFolder(lastChannel));
      target = sw.get();
      // The Pause -> Settings -> Audio rows: live values from the objects above, applied
      // back to them (and written to cfgPath) when a row changes in the game. readLive runs
      // on the sink thread; onChanged runs on NativeSink's settings worker thread (only
      // for the fields its mask says changed, so the config fsync never stalls audio),
      // and sink->stop() below joins that thread before sw, covers, lib or the tracked
      // gains go out of scope, so the references they capture (all declared in this
      // branch or main) stay valid for every call. readLive is captured by value in
      // onChanged, so that copy outlives this block too.
      {
        sr::SettingsMenuOptions opts;
        opts.hasOnlineCovers = covers != nullptr;
        opts.captureUnmatched = false;
        sr::SettingsValues initial;
        initial.volume = native->volume();
        initial.boostDb = int(std::lround(cfg.boostDb));
        initial.musicBoostDb = int(std::lround(cfg.musicBoostDb));
        initial.airplayBoostDb = int(std::lround(cfg.airplayBoostDb));
        initial.spotifyInput = sw ? sw->inputEnabled(sr::FolderKind::Spotify) : cfg.spotify;
        initial.localInput = sw ? sw->inputEnabled(sr::FolderKind::Files) : cfg.music;
        initial.dlnaInput = sw ? sw->inputEnabled(sr::FolderKind::Dlna) : cfg.dlna;
        initial.airplayInput = sw ? sw->inputEnabled(sr::FolderKind::AirPlay) : cfg.airplay;
        initial.wheelIcon = native->wheelIcon();
        initial.wheelHint = int32_t(cfg.wheelHint);
        initial.liveLabel = native->liveLabel();
        initial.coverSource = covers ? int32_t(covers->source()) : 0;
        std::function<sr::SettingsValues()> readLive = [&settingsMu, &settingsBoostDb, &settingsMusicBoostDb,
                                                        &settingsAirPlayBoostDb, native, &sw, &covers, &cfg] {
          std::lock_guard<std::mutex> l(settingsMu);
          sr::SettingsValues v;
          v.volume = native->volume();
          v.boostDb = settingsBoostDb;
          v.musicBoostDb = settingsMusicBoostDb;
          v.airplayBoostDb = settingsAirPlayBoostDb;
          v.spotifyInput = sw ? sw->inputEnabled(sr::FolderKind::Spotify) : cfg.spotify;
          v.localInput = sw ? sw->inputEnabled(sr::FolderKind::Files) : cfg.music;
          v.dlnaInput = sw ? sw->inputEnabled(sr::FolderKind::Dlna) : cfg.dlna;
          v.airplayInput = sw ? sw->inputEnabled(sr::FolderKind::AirPlay) : cfg.airplay;
          v.wheelIcon = native->wheelIcon();
          v.wheelHint = int32_t(native->hintMode());
          v.liveLabel = native->liveLabel();
          v.coverSource = covers ? int32_t(covers->source()) : 0;
          return v;
        };
        native->setSettingsConfig(std::move(opts), initial, readLive,
                                  [readLive, &settingsMu, &settingsBoostDb, &settingsMusicBoostDb,
                                   &settingsAirPlayBoostDb, &cfgPath, native, &sw, &covers, &startDlna, &stopDlna,
                                   &startAirPlay, &stopAirPlay](const sr::SettingsValues& v, uint32_t mask) {
          // Only the fields the mask names: v is a snapshot from when the sink thread
          // polled the game, so applying an unmasked field could revert a newer host change.
          const sr::SettingsValues live = readLive();
          std::vector<std::pair<std::string, std::string>> updates;
          if ((mask & sr::SettingsMenu::kChangedVolume) && v.volume != live.volume) {
            native->setVolume(v.volume);
            updates.emplace_back("volume", std::to_string(v.volume));
          }
          const bool boostChanged = (mask & sr::SettingsMenu::kChangedBoostDb) && v.boostDb != live.boostDb;
          const bool musicBoostChanged =
              (mask & sr::SettingsMenu::kChangedMusicBoostDb) && v.musicBoostDb != live.musicBoostDb;
          const bool airPlayBoostChanged =
              (mask & sr::SettingsMenu::kChangedAirPlayBoostDb) && v.airplayBoostDb != live.airplayBoostDb;
          if (boostChanged || musicBoostChanged || airPlayBoostChanged) {
            // NaN leaves a gain unchanged in setGains; do not overwrite unchanged
            // gains with the rounded integers held in SettingsValues.
            const float unchanged = std::numeric_limits<float>::quiet_NaN();
            float boostDb = unchanged, musicBoostDb = unchanged, airPlayBoostDb = unchanged;
            {
              std::lock_guard<std::mutex> l(settingsMu);
              if (boostChanged) {
                settingsBoostDb = v.boostDb;
                boostDb = float(settingsBoostDb);
              }
              if (musicBoostChanged) {
                settingsMusicBoostDb = v.musicBoostDb;
                musicBoostDb = float(settingsMusicBoostDb);
              }
              if (airPlayBoostChanged) {
                settingsAirPlayBoostDb = v.airplayBoostDb;
                airPlayBoostDb = float(settingsAirPlayBoostDb);
              }
            }
            if (sw) sw->setGains(boostDb, musicBoostDb, airPlayBoostDb);
            if (boostChanged) updates.emplace_back("boost_db", std::to_string(v.boostDb));
            if (musicBoostChanged)
              updates.emplace_back("music_boost_db", std::to_string(v.musicBoostDb));
            if (airPlayBoostChanged)
              updates.emplace_back("airplay_boost_db", std::to_string(v.airplayBoostDb));
          }
          if (mask & sr::SettingsMenu::kChangedSpotifyInput) {
            if (sw) sw->setInputEnabled(sr::FolderKind::Spotify, v.spotifyInput);
            if (native && sw) native->setMultiInput(sw->enabledFolderCount() > 1);
            updates.emplace_back("spotify", v.spotifyInput ? "1" : "0");
          }
          if (mask & sr::SettingsMenu::kChangedLocalInput) {
            if (sw) sw->setInputEnabled(sr::FolderKind::Files, v.localInput);
            if (native && sw) native->setMultiInput(sw->enabledFolderCount() > 1);
            updates.emplace_back("music", v.localInput ? "1" : "0");
          }
          if (mask & sr::SettingsMenu::kChangedDlnaInput) {
            if (v.dlnaInput) {
              // g_running guard: an edit drained during shutdown must not start a receiver
              if (g_running.load() && startDlna() && sw) sw->setInputEnabled(sr::FolderKind::Dlna, true);
            } else {
              stopDlna(true);
            }
            if (native && sw) native->setMultiInput(sw->enabledFolderCount() > 1);
            updates.emplace_back("dlna", (sw && sw->inputEnabled(sr::FolderKind::Dlna)) ? "1" : "0");
          }
          if (mask & sr::SettingsMenu::kChangedAirPlayInput) {
            if (v.airplayInput) {
              // g_running guard: an edit drained during shutdown must not start a receiver
              if (g_running.load() && startAirPlay() && sw) sw->setInputEnabled(sr::FolderKind::AirPlay, true);
            } else {
              stopAirPlay(true);
            }
            if (native && sw) native->setMultiInput(sw->enabledFolderCount() > 1);
            updates.emplace_back("airplay", (sw && sw->inputEnabled(sr::FolderKind::AirPlay)) ? "1" : "0");
          }
          if ((mask & sr::SettingsMenu::kChangedWheelIcon) && v.wheelIcon != live.wheelIcon) {
            native->setWheelIcon(v.wheelIcon);
            updates.emplace_back("wheel_icon", v.wheelIcon ? "1" : "0");
          }
          if ((mask & sr::SettingsMenu::kChangedWheelHint) && v.wheelHint != live.wheelHint) {
            const sr::HintMode m = sr::clampHintMode(v.wheelHint);
            native->setHintMode(m);
            updates.emplace_back("wheel_hint", sr::hintModeName(m));
          }
          if ((mask & sr::SettingsMenu::kChangedLiveLabel) && v.liveLabel != live.liveLabel) {
            native->setLiveLabel(v.liveLabel);
            updates.emplace_back("live_label", v.liveLabel == 0 ? "0" : v.liveLabel == 1 ? "watch" : "1");
          }
          if ((mask & sr::SettingsMenu::kChangedCoverSource) && covers) {
            if (v.coverSource == 0) {
              covers->setSource(sr::OnlineCovers::Source::None);
              updates.emplace_back("online_covers", "0");
            } else if (v.coverSource == 1) {
              covers->setSource(sr::OnlineCovers::Source::Deezer);
              updates.emplace_back("online_covers", "1");
              updates.emplace_back("cover_source", "deezer");
            } else if (v.coverSource == 2) {
              covers->setSource(sr::OnlineCovers::Source::MusicBrainz);
              updates.emplace_back("online_covers", "1");
              updates.emplace_back("cover_source", "musicbrainz");
            }
            sr::healthSnapshot().noteOnline(sr::OnlineCovers::sourceName(covers->source()), false);
          }
          if (!updates.empty()) {
            std::string err;
            if (!sr::updateConfigFile(cfgPath, updates, &err))
              sr::logf("settings: cannot save the changed settings to %s: %s", cfgPath.c_str(), err.c_str());
          }
        });
      }
    } else {
      if (cfg.dlna) startDlna();  // toast fallback (no StationSwitch)
      if (cfg.airplay) startAirPlay();  // toast fallback (no StationSwitch)
      target = spotify;
    }
    if (native) {
      sr::healthSnapshot().noteOnline(covers ? sr::OnlineCovers::sourceName(covers->source()) : "none", false);
    }
    net.run(pipe, g_running);
    g_running = false;
    target = nullptr;
    stations = nullptr;
    // The sink's input thread may be inside a wheel command that uses sw / files / link / dlnaSrc right
    // now: stop it (and the game side) before they go away. stop() is idempotent, and joining
    // the sink first also joins its settings worker, so no live DLNA or AirPlay toggle can
    // race stopDlna or stopAirPlay.
    sink->stop();
    stopDlna(false);
    stopAirPlay(false);
    if (filesThread.joinable()) filesThread.join();
    link.reset();
  }

  target = nullptr;
  g_running = false;
  if (quitWatcher.joinable()) quitWatcher.join();
  if (drain.joinable()) drain.join();
  sink->stop();
  // Both the sink thread and the quit-watcher are joined now: a full drain is
  // safe (never concurrent with the quit-watcher's bounded flush).
  sr::flushSinkLogs(64);
  // Snapshot writer stop: signal only (no join), so a hung filesystem cannot
  // hold up shutdown; its thread exits on its own.
  sr::stopHealthSnapshotWriter();
  // Heartbeat stop is inside the same armed window: joins the writer and
  // unlinks its file, so a hang here is still ended by the deadline.
  sr::stopHeartbeatWriter();
  sr::logf("stopped cleanly");
  // Deliberately no disarm()/stop() here, above all not just because
  // "stopped cleanly" logged: returning destructs the remaining locals
  // (sink, game objects, wav, ...) still under the armed deadline, and only
  // then does RunFilesGuard remove the matching pid/intent files and stop
  // the timer (see its declaration at the top of main).
  return 0;
}
