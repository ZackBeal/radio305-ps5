#pragma once
// Plays the pipeline through VI-Patch's "Custom" station by filling the game-memory
// ring (see game/vipatch_layout.hpp). This is a drop-in for vi-radio.elf's inject
// mode: VI-Patch keeps doing the hooking, station unlock, wheel label and R2/L2.
#include <atomic>
#include <functional>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "../audio/leveler.hpp"
#include "../game/game_memory.hpp"
#include "sinks.hpp"

namespace sr {

class VipatchSink final : public PcmSink, public MetadataSink {
 public:
  explicit VipatchSink(GameMemory& mem, std::string stationName = "Spotify")
      : mem_(mem), station_(std::move(stationName)) {}
  // First line of the wheel label (the tuned folder's name).
  void setStation(const std::string& name) {
    std::lock_guard<std::mutex> lk(titleMx_);
    station_ = name;
  }
  // Stop showing (and re-asserting) our art: a music folder's own picture is up.
  void clearCover() {
    std::lock_guard<std::mutex> lk(coverMx_);
    cover_.clear();
    coverDirty_ = false;
  }
  // Called on the sink thread when a (new) game's ring is found.
  void setOnRingReady(std::function<void()> fn) {
    std::lock_guard<std::mutex> lk(ringCbMx_);
    onRingReady_ = std::move(fn);
  }
  ~VipatchSink() override { stop(); }

  // PcmSink
  const char* name() const override { return "vi-patch"; }
  AudioFormat format() const override;
  bool start(PcmPipeline& pipe) override;
  void stop() override;
  bool handlesOffAir() const override { return true; }

  // MetadataSink: becomes the wheel label "<station>~n~<title>~n~<artist>"
  void onNowPlaying(const NowPlaying& np) override;
  // Album art -> the Custom station's icon on the radio wheel (VI-Patch's texture).
  void onCoverArt(const std::vector<uint8_t>& rgba) override;

  // From VI-Patch's control port (pause = Radio Off / game closed).
  void setGateOpen(bool open) { gateOpen_ = open; }
  void setVolume(int v) { volume_ = v < 0 ? 0 : v > 100 ? 100 : v; gainDirty_ = true; }
  int volume() const { return volume_; }
  // Make-up gain (dB) with a peak limiter; call before start().
  void setBoostDb(float db) { leveler_.setBoostDb(db); }
  // false: label, icon and gain only; the audio goes another way (sink=native).
  void setAudio(bool on) { audio_ = on; }
  // diag_onfoot: log the game's vehicle-radio state and hook counters (read only).
  void setRadioDiag(bool on) { diag_ = on; }

  // Exposed for tests / status.
  bool ringReady() const { return ring_ != 0; }
  bool offAir() const { return offAir_; }
  uint64_t iconWrites() const { return iconWrites_; }
  static std::string formatLabel(const std::string& station, const std::string& title,
                                 const std::string& artist);

 private:
  void run();
  void tick();
  void writeGain();
  void writeTitle();
  bool writeFrames(const int16_t* frames, uint32_t n);
  void iconTick(double now);
  void diagTick(double now);
  uint64_t locateIconPixels();

  GameMemory& mem_;
  PcmPipeline* pipe_ = nullptr;
  std::string station_;  // guarded by titleMx_
  std::mutex ringCbMx_;
  std::function<void()> onRingReady_;  // guarded by ringCbMx_
  std::thread thread_;
  std::atomic<bool> running_{false};
  std::atomic<bool> gateOpen_{true};
  std::atomic<int> volume_{70};
  std::atomic<bool> gainDirty_{true};

  std::mutex titleMx_;
  std::string title_;
  std::atomic<bool> titleDirty_{true};

  // sink-thread state
  std::atomic<uint64_t> ring_{0};  // read by other threads (ringReady)
  uint32_t w_ = 0;
  uint64_t seenFlushGen_ = 0;
  uint32_t lastRpos_ = 0, lastRposMs_ = 0, drainMs_ = 0;
  bool haveClock_ = false;
  std::atomic<bool> offAir_{false};
  double nextAttach_ = 0, nextTitleRefresh_ = 0;
  std::vector<int16_t> scratch_;
  Leveler leveler_;
  bool diag_ = false;
  bool audio_ = true;
  double nextDiag_ = 0, nextDiagRate_ = 0;
  std::string lastDiag_;
  uint32_t lastCalls_ = 0, lastHits_ = 0, lastRpos_d_ = 0;

  std::mutex coverMx_;
  std::vector<uint8_t> cover_;  // guarded by coverMx_
  std::atomic<bool> coverDirty_{false};
  uint64_t iconMem_ = 0;
  double nextIconCheck_ = 0;
  bool iconWarned_ = false;
  std::atomic<uint64_t> iconWrites_{0};
};

}  // namespace sr
