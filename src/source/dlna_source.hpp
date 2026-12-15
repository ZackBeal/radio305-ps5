// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 ZackBeal
#pragma once
// Production DLNA MediaRenderer source: SSDP discovery, an HTTP/SOAP server
// backed by dlna::Renderer, and a playback worker that streams the URI a
// controller sets through StreamingAudio (resampled to 48 kHz) into the
// PcmPipeline. PCM is only pushed while setActive(true) (the station gating
// from StationSwitch); the fetch itself pauses when inactive or paused, so
// resuming continues where the stream left off.
#include <atomic>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "../audio/pcm_pipeline.hpp"
#include "../dlna/avtransport.hpp"
#include "../dlna/didl.hpp"
#include "../dlna/media_fetcher.hpp"
#include "../dlna/renderer.hpp"
#include "../dlna/ssdp.hpp"
#include "controllable.hpp"

namespace sr {

struct DlnaConfig {
  std::string friendlyName = "Radio 305";
  std::string uuid;          // if empty, derived deterministically from friendlyName
  std::string bindAddress;   // optional IPv4 override (empty = auto-detect)
  int httpPort = 9205;       // 0 = ephemeral port (for tests)
  bool enableSsdp = true;    // false in unit tests to avoid UDP :1900 conflicts
};

enum class DlnaState { Idle, Playing, Paused };

struct DlnaStatus {
  DlnaState state = DlnaState::Idle;
  std::string title;
  std::string artist;
  std::string album;
  std::string albumArtUri;
};

class DlnaSource final : public Controllable {
 public:
  static constexpr uint32_t kRate = 48000;
  using StatusFn = std::function<void(const DlnaStatus&)>;
  using CoverFn = std::function<void(const std::vector<uint8_t>&)>;  // 128x128 RGBA, empty = clear

  DlnaSource(DlnaConfig cfg, PcmPipeline& pipe, StatusFn onStatus, CoverFn onCover = {});
  ~DlnaSource();

  DlnaSource(const DlnaSource&) = delete;
  DlnaSource& operator=(const DlnaSource&) = delete;

  // Starts HTTP server (+ SSDP if enableSsdp). Returns false if HTTP bind/listen fails.
  // If SSDP bind :1900 fails, log a warning and keep HTTP running.
  bool start();
  // Stops SSDP, HTTP, in-flight media fetch, cover art fetch, and joins all threads quickly (<1s).
  // Idempotent; also called by ~DlnaSource().
  void stop();

  // Gating from StationSwitch: only push PCM to PcmPipeline when active_ is true.
  void setActive(bool active);
  bool active() const { return active_.load(); }

  // Controllable (wheel):
  void next() override {}
  void previous() override {}
  void setPaused(bool p) override;  // local GTA pause/resume

  int boundPort() const { return boundPort_.load(); }
  std::string advertiseIp() const;
  // Atomically attaches callbacks and replays the current status (if not
  // Idle) and cover (if any) to them, serialized against live callbacks via
  // cbMu_ so no live invocation can interleave with the replay. The
  // constructor's callbacks remain for tests / non-native callers.
  void setCallbacks(StatusFn onStatus, CoverFn onCover);
  DlnaStatus status() const;
  // Snapshot of the last decoded cover art (128x128 RGBA, empty if none), so
  // a caller attaching late can replay an early cover just like status().
  std::vector<uint8_t> cover() const;

 private:
  struct Listener final : sr::dlna::avtransport::Listener {
    explicit Listener(DlnaSource* s) : self(s) {}
    DlnaSource* self;
    void onSetUri(std::string_view uri, std::string_view metadata) override;
    void onPlay() override;
    void onPause() override;
    void onStop() override;
  };

  void onSetUri(std::string_view uri, std::string_view metadata);
  void onPlay();
  void onPause();
  void onStop();

  void httpLoop();
  void ssdpLoop();
  void runPlayback(std::string url, std::string protocolInfo, uint64_t gen);
  void runArtFetch(std::string url, uint64_t seq);
  void stopPlayback();   // signal + cancel fetcher + join (never under mu_)
  void stopArt();        // signal + cancel fetcher + join (never under mu_)
  void startArtFetch(std::string url);
  DlnaStatus snapshotStatus() const;
  // Sets status_ under mu_ (bumping statusSeq_ and writing it to seqOut),
  // returns the snapshot to notify with (call notifyStatus after releasing mu_).
  DlnaStatus applyStatus(DlnaState state, const std::string& title, const std::string& artist,
                         const std::string& album, const std::string& artUri, uint64_t& seqOut);
  void notifyStatus(const DlnaStatus& st, uint64_t seq);
  void notifyCover(const std::vector<uint8_t>& rgba, uint64_t seq);

  DlnaConfig cfg_;
  PcmPipeline& pipe_;
  std::mutex cbMu_;  // guards onStatus_/onCover_ and serializes their invocation
  StatusFn onStatus_;
  CoverFn onCover_;
  uint64_t deliveredStatusSeq_ = 0;  // guarded by cbMu_
  uint64_t deliveredCoverSeq_ = 0;   // guarded by cbMu_
  std::string uuid_;           // normalised "uuid:..." form
  mutable std::mutex advertiseMu_;  // guards advertiseIp_
  std::string advertiseIp_;    // detected in start(), updated by ssdpLoop()

  Listener listener_;
  std::unique_ptr<sr::dlna::Renderer> renderer_;
  std::unique_ptr<sr::dlna::Ssdp> ssdp_;

  mutable std::mutex mu_;      // guards status_, uri_, didlMeta_, cover_
  DlnaStatus status_;
  std::string uri_;
  sr::dlna::didl::TrackMeta didlMeta_;
  std::vector<uint8_t> cover_;  // last decoded cover art RGBA (empty = none)
  uint64_t statusSeq_ = 0;      // guarded by mu_
  uint64_t coverSeq_ = 0;       // guarded by mu_

  std::atomic<bool> active_{false};
  std::atomic<bool> stopping_{false};
  std::atomic<bool> running_{false};
  std::atomic<bool> workerStop_{false};
  std::atomic<bool> soapPaused_{false};
  std::atomic<bool> localPaused_{false};
  std::atomic<int> boundPort_{0};
  std::atomic<int> listenFd_{-1};
  std::atomic<uint64_t> playGen_{0};
  std::atomic<uint64_t> endedGen_{0};
  std::atomic<uint32_t> elapsedSec_{0};
  std::atomic<uint64_t> artSeq_{0};

  std::mutex fetcherMu_;
  sr::dlna::MediaFetcher* activeFetcher_ = nullptr;  // guarded by fetcherMu_
  std::mutex artFetcherMu_;
  sr::dlna::MediaFetcher* artFetcher_ = nullptr;     // guarded by artFetcherMu_

  std::mutex stopMu_;          // serializes stop() (idempotent under races)
  std::mutex playbackMu_;      // serializes playback thread start/join
  std::thread playbackThread_;
  std::mutex artMu_;           // serializes art thread start/join
  std::thread artThread_;
  std::thread httpThread_;
  std::thread ssdpThread_;
};

}  // namespace sr
