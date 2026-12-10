#pragma once
// sink=native: our own audio path into GTA VI's radio, without VI-Patch's ring and without ever
// stopping the game (see docs/gta6-radio-re.md and docs/native-radio-plan.md).
//
// Once the game's radio is live, BlockMapper gives us an RWX block at a fixed address right after
// the image (made through a one-shot bootstrap the game's own audio thread runs; reused if an
// earlier run left it). Our mixer (src/game/mixer/mixer.c) goes into it, and the radio wave
// player's vtable slot 0 is pointed at it with one live 8-byte write. The mixer calls whatever
// slot 0 held before (GenerateFrame, or another mod's hook such as VI-Patch's), then, for players
// of the target station, writes this mixer tick's 256 frames from the ring into their channel
// buffers. This sink keeps that ring fed from the pipeline (<= 0.3 s ahead), follows skips
// (flush), other mods re-hooking and game restarts. On stop it puts the old pointer back and
// disables the mixer; the block stays (the game's process owns it) for the next run.
//
// Target station: the hidden station 0xFD094486 (sound id read from the station list), whose
// unlock, name and icon are still VI-Patch's (stage 1), or a fixed sound id for tests.
#include <atomic>
#include <cstdint>
#include <functional>
#include <thread>
#include <vector>

#include "../audio/leveler.hpp"
#include "../game/block_mapper.hpp"
#include "../game/game_kernel.hpp"
#include "../game/game_memory.hpp"
#include "../game/sig_values.hpp"
#include "sinks.hpp"

namespace sr {

class NativeSink final : public PcmSink {
 public:
  static constexpr uint32_t kStationHash = 0xFD094486u;  // the hidden station Custom uses
  static constexpr uint64_t kBlockSize = 0x40000;
  static constexpr uint64_t kOffState = 0x1000, kOffRing = 0x4000;
  static constexpr uint32_t kRingFrames = 16384;  // = mixer.c RING
  static constexpr uint32_t kHighWater = 48000 * 3 / 10;
  static constexpr uint64_t kModuleBase = 0x400000;  // the eboot's load address

  NativeSink(GameMemory& mem, GameKernel& kern, SigValues sigs)
      : mem_(mem), kern_(kern), mapper_(mem, kern), sigs_(std::move(sigs)) {}
  ~NativeSink() override { stop(); }

  const char* name() const override { return "native"; }
  AudioFormat format() const override { return {48000, 2}; }
  bool start(PcmPipeline& pipe) override;
  void stop() override;
  bool handlesOffAir() const override { return true; }

  void setVolume(int v) { volume_ = v < 0 ? 0 : v > 100 ? 100 : v; gainDirty_ = true; }
  void setBoostDb(float db) { leveler_.setBoostDb(db); }
  void setGateOpen(bool open) { gateOpen_ = open; }
  // Play on this station sound id instead of the hidden one (tests without VI-Patch's unlock);
  // kTunedStation = whichever station is tuned when the mixer installs.
  static constexpr int kTunedStation = -2;
  static constexpr uint64_t kOffTuned = 0xF68;  // radio_mgr: the tuned station object (live 2026-12-09)
  void setStation(int soundId) { fixedStation_ = soundId; }
  // Installing waits while this returns a reason (nullptr = go). Stage 1: VI-Patch must hook
  // slot 0 first; if it finds our mixer there it takes the game for another build and turns its
  // radio side off (no unlock refresh, label or L3). Called from the sink thread.
  void setInstallGate(std::function<const char*()> gate) { gate_ = std::move(gate); }
  bool installed() const { return block_ != 0; }
  bool offAir() const { return offAir_; }

  // start() without the thread (tests drive step() themselves).
  bool prepare(PcmPipeline& pipe);
  // One step of the sink thread (public for tests; start() runs it every 10 ms).
  void step(double nowSeconds);
  // Old pointer back into slot 0 and the mixer disabled (the sink thread does this on stop).
  void uninstall();
  BlockMapper& mapper() { return mapper_; }  // tests: fake clock

  // Where the bootstrap and the block go, from the end of the eboot's bss (sigscan export
  // image.bss_end): 0x800 into the free tail after it (2026-12-09: 0xE7C5D00), and the third
  // 256 KB slot after the image (0xE880000; VI-Patch's block takes the first).
  static uint64_t gapFor(uint64_t bssEnd) { return ((bssEnd + 0xFF) & ~0xFFull) + 0x800; }
  static uint64_t blockFor(uint64_t bssEnd) { return ((((bssEnd + 0x3FFF) & ~0x3FFFull) + 0x3FFFF) & ~0x3FFFFull) + 0x80000; }

 private:
  struct Addrs {  // module-relative values from the signature table
    uint64_t vt = 0, gen = 0, mixer = 0, pool = 0, engine = 0, tick = 0, mgr = 0, count = 0, list = 0, asset = 0;
    uint64_t bssEnd = 0, gotMprot = 0, gotErr = 0;
  };
  bool resolve();
  bool install(double now);
  bool writeFrames(const int16_t* f, uint32_t n);
  int targetSoundId();
  void sleepS(double s);

  GameMemory& mem_;
  GameKernel& kern_;
  BlockMapper mapper_;
  SigValues sigs_;
  Addrs a_;
  bool resolved_ = false;
  int fixedStation_ = -1;
  std::function<const char*()> gate_;
  PcmPipeline* pipe_ = nullptr;
  std::thread thread_;
  std::atomic<bool> running_{false};
  std::atomic<int> volume_{100};
  std::atomic<bool> gainDirty_{true}, gateOpen_{true}, offAir_{false};
  Leveler leveler_;

  // sink-thread state
  uint64_t block_ = 0, old_ = 0;
  int pid_ = -1;
  uint32_t w_ = 0, lastRpos_ = 0, lastCalls_ = 0, lastTick_ = 0;
  bool behind_ = false;  // another hook in slot 0 calls us
  double lastRposT_ = 0, drainT_ = 0, nextTry_ = 0, nextCheck_ = 0;
  uint64_t seenFlushGen_ = 0;
  std::vector<int16_t> scratch_;
  const char* lastWhy_ = nullptr;
};

}  // namespace sr
