// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 ZackBeal
// NativeSink + BlockMapper against a fake game: the bootstrap's one-shot mmap, install with live
// slot writes, ring feed, flush, other hooks (bypassing us or calling us), game restart, block
// reuse, an orphaned mixer, uninstall, and the cases that must refuse.
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdio>
#include <cstring>
#include <map>
#include <memory>
#include <mutex>
#include <set>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "audio/pcm_pipeline.hpp"
#include "config.hpp"
#include "game/block_mapper.hpp"
#include "game/boot/boot_bin.h"
#include "game/game_kernel.hpp"
#include "game/game_memory.hpp"
#include "game/mixer/mixer_bin.h"
#include "health_snapshot.hpp"
#include "platform/platform.hpp"
#include "sink/native_sink.hpp"

using namespace sr;
static int g_fail = 0;
#define CHECK(c) \
  do { if (!(c)) { std::fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); ++g_fail; } } while (0)

constexpr uint64_t B = NativeSink::kModuleBase;
constexpr uint64_t VT = 0xA395598, GEN = 0x6049F0, MGR = 0xDCEC6C0, BSS_END = 0xE7C54E8;
constexpr uint64_t GOT_MPROT = 0xA3EA9A8, GOT_ERR = 0xA3EA5F0;
constexpr uint64_t MMAP = 0x800012970, MPROT = 0x800015000, ERR = 0x800002d80;
constexpr uint64_t ENGINE = 0xE7BB860, TICK = 0x1548;
const uint64_t GAP = B + NativeSink::gapFor(BSS_END), BLK = B + NativeSink::blockFor(BSS_END);

class FakeKernel final : public GameKernel {
 public:
  int protection(uint64_t va, size_t) override {
    auto it = prot.find(va);
    return it == prot.end() ? -1 : it->second;
  }
  bool setProtection(uint64_t va, size_t, int p) override {
    if (!prot.count(va) || refuse) return false;
    prot[va] = p;
    return true;
  }
  uint64_t libkernelSymbol(const char* nid) override {
    if (!std::strcmp(nid, "BPE9s9vQQXo")) return MMAP;
    if (!std::strcmp(nid, "vSMAm3cxYTY")) return MPROT;
    if (!std::strcmp(nid, "9BcDykPmo1I")) return ERR;
    return 0;
  }
  std::map<uint64_t, int> prot;  // map entry start -> protection (the tests only ask exact starts)
  bool refuse = false;
};

class FakeGame final : public GameMemory {
 public:
  explicit FakeGame(FakeKernel& k) : k_(k) {}
  bool attach() override { return pid_ > 0; }
  bool attached() const override { return pid_ > 0; }
  int pid() const override { return pid_; }
  bool read(uint64_t va, void* dst, size_t n) override {
    auto* d = static_cast<uint8_t*>(dst);
    for (size_t i = 0; i < n; ++i) {
      auto it = mem_.find(va + i);
      d[i] = it == mem_.end() ? 0 : it->second;
    }
    return pid_ > 0;
  }
  bool write(uint64_t va, const void* src, size_t n) override {
    if (failWriteOnce.erase(va)) return false;  // an injected transient failure
    const auto* s = static_cast<const uint8_t*>(src);
    writeLog_.push_back({va, n, ++writeStep_});
    for (size_t i = 0; i < n; ++i) mem_[va + i] = s[i];
    ++writes;
    uint64_t v = 0;
    if (va == B + VT && n == 8 && (std::memcpy(&v, src, 8), isGap(v))) {
      bootGap = v;
      ++bootRuns;
      if (audioRuns) runBootstrap();  // the game's audio thread calls slot 0
    }
    return pid_ > 0;
  }
  // What boot.s does on its first call: mmap(blk, size, RW, FIXED|EXCL) then flag = 2.
  void runBootstrap() {
    const uint64_t G = bootGap;
    const uint64_t fn = get<uint64_t>(G + kBootMmap), blk = get<uint64_t>(G + kBootBlk);
    if (get<uint32_t>(G + kBootFlag) != 0 || fn != MMAP) return;
    if (k_.prot.count(blk) || refuseMap.count(blk)) {  // MAP_EXCL: something is there already
      put<uint64_t>(G + kBootResult, ~0ull);
      put<uint32_t>(G + kBootErr, 12);
    } else {
      k_.prot[blk] = 3;
      put<uint64_t>(G + kBootResult, blk);
    }
    put<uint32_t>(G + kBootFlag, 2);
  }
  template <class T>
  void put(uint64_t va, T v) { for (size_t i = 0; i < sizeof v; ++i) mem_[va + i] = reinterpret_cast<uint8_t*>(&v)[i]; }
  template <class T>
  T get(uint64_t va) { T v{}; read(va, &v, sizeof v); return v; }
  struct Write {
    uint64_t addr;
    size_t size;
    int step;
  };
  const std::vector<Write>& writeLog() const { return writeLog_; }
  FakeKernel& k_;
  int pid_ = 100;
  int writes = 0, bootRuns = 0;
  std::vector<Write> writeLog_;
  int writeStep_ = 0;
  bool audioRuns = true;
  std::set<uint64_t> refuseMap;
  std::set<uint64_t> failWriteOnce;  // addresses whose next write fails once
  uint64_t bootGap = 0;  // the window the slot was pointed at
  static bool isGap(uint64_t v) {
    for (int i = 0; i < NativeSink::kGapChoices; ++i)
      if (v == B + NativeSink::gapFor(BSS_END, i)) return true;
    return false;
  }  // taken between our look and the game's mmap (a race)
  std::map<uint64_t, uint8_t> mem_;
};

static void setupGame(FakeGame& g, FakeKernel& k) {
  k.prot.clear();
  for (int i = 0; i < NativeSink::kGapChoices; ++i) k.prot[B + NativeSink::gapFor(BSS_END, i)] = 3;  // the bss's last page
  g.put<uint64_t>(B + VT, B + GEN);
  g.put<uint64_t>(B + 0x200, B + GEN);  // stable fingerprint separate from the hooked slot
  g.put<uint64_t>(B + GOT_MPROT, MPROT);
  g.put<uint64_t>(B + GOT_ERR, ERR);
  const uint64_t eng = 0x1100000000ull;
  g.put<uint64_t>(B + ENGINE, eng);
  g.put<uint32_t>(eng + TICK, 1);
  const uint64_t mgr = 0x1000000000ull, st0 = mgr + 0x2000, st1 = mgr + 0x3000, a0 = mgr + 0x4000, a1 = mgr + 0x5000;
  g.put<uint64_t>(B + MGR, mgr);
  g.put<uint32_t>(mgr + 0x840, 2);
  g.put<uint64_t>(mgr + 0x40, st0);
  g.put<uint64_t>(mgr + 0x48, st1);
  g.put<uint64_t>(st0 + 0x368, a0);
  g.put<uint32_t>(a0 + 8, 0x12345678);
  g.put<uint16_t>(st0 + 8, 13);
  g.put<uint64_t>(st1 + 0x368, a1);
  g.put<uint32_t>(a1 + 8, 0xFD094486u);
  g.put<uint16_t>(st1 + 8, 52);
  // Immutable emitter vtable slots the takeover's geofence checks match (see takeoverSigs).
  for (int i = 0; i < 4; ++i) {
    g.put<uint64_t>(B + 0xa350fa0 + uint64_t(i) * 8, B + 0x1715b40 + uint64_t(i) * 8);
    g.put<uint64_t>(B + 0xa350d40 + uint64_t(i) * 8, B + 0x4514e80 + uint64_t(i) * 8);
  }
}

static const char kSigs[] =
    "wave_player_vtable=0xa395598\nwave_player_generate=0x6049f0\nmixer=0xdd42b98\nmixer.pool=0x28\n"
    "audio_engine=0xe7bb860\naudio_engine.tick=0x1548\nradio_mgr=0xdcec6c0\nradio_mgr.count=0x840\n"
    "radio_mgr.list=0x40\nstation.asset=0x368\nimage.bss_end=0xe7c54e8\n"
    "import.sceKernelMprotect=0xa3ea9a8\nimport.__error=0xa3ea5f0\n# comment\nbad line\n";

static SigValues sigs(const std::string& extra = {}, bool addFixtureCheck = true) {
  SigValues s;
  CHECK(s.parse(std::string(kSigs) + extra + (addFixtureCheck ? "check.0x200=0x6049f0\n" : "")));
  return s;
}

// Fake time for the mapper (its 5 s wait and 1 s settle), so the test runs instantly.
static double g_clock = 0;
static void fakeTime(NativeSink& s) {
  s.mapper().setTime([] { return g_clock; }, [](double d) { g_clock += d; });
}

int main() {
  Config config;
  CHECK(config.netBind == "127.0.0.1" && !config.sigsUnchecked);
  CHECK(config.set("net_bind", "0.0.0.0") && config.set("sigs_unchecked", "1"));
  config.clamp();
  CHECK(config.netBind == "0.0.0.0" && config.sigsUnchecked);
  CHECK(config.set("net_bind", "192.0.2.10") && config.set("sigs_unchecked", "0"));
  config.clamp();
  CHECK(config.netBind == "192.0.2.10" && !config.sigsUnchecked);
  CHECK(config.set("net_bind", "not-an-address"));
  config.clamp();
  CHECK(config.netBind == "127.0.0.1");

  // wheel hint combinations: Play/Pause (RUP), Skip (LT/RT), Input (LT+RT), and the wheel-hint.txt override
  {
    using sr::PauseAction;
    const std::string pPause = "~INPUT_SCRIPT_RUP~ Pause", pPlay = "~INPUT_SCRIPT_RUP~ Play";
    // skippable + pause/play, multi and single input
    CHECK(NativeSink::buildHint(true, PauseAction::Pause, true, "", "") ==
          pPause + "   ~INPUT_SCRIPT_LT~/~INPUT_SCRIPT_RT~ Skip   ~INPUT_SCRIPT_LT~+~INPUT_SCRIPT_RT~ Input");
    CHECK(NativeSink::buildHint(true, PauseAction::Play, true, "", "") ==
          pPlay + "   ~INPUT_SCRIPT_LT~/~INPUT_SCRIPT_RT~ Skip   ~INPUT_SCRIPT_LT~+~INPUT_SCRIPT_RT~ Input");
    CHECK(NativeSink::buildHint(true, PauseAction::Pause, false, "", "") ==
          pPause + "   ~INPUT_SCRIPT_LT~/~INPUT_SCRIPT_RT~ Skip");
    CHECK(NativeSink::buildHint(true, PauseAction::Play, false, "", "") ==
          pPlay + "   ~INPUT_SCRIPT_LT~/~INPUT_SCRIPT_RT~ Skip");
    // skippable + none
    CHECK(NativeSink::buildHint(true, PauseAction::None, true, "", "") == NativeSink::kHintInputs);
    CHECK(NativeSink::buildHint(true, PauseAction::None, false, "", "") == NativeSink::kHintSkip);
    // non-skippable + pause/play (e.g. DLNA playing): Pause offered, no Skip
    CHECK(NativeSink::buildHint(false, PauseAction::Pause, true, "", "") ==
          pPause + "   ~INPUT_SCRIPT_LT~+~INPUT_SCRIPT_RT~ Input");
    CHECK(NativeSink::buildHint(false, PauseAction::Play, true, "", "") ==
          pPlay + "   ~INPUT_SCRIPT_LT~+~INPUT_SCRIPT_RT~ Input");
    CHECK(NativeSink::buildHint(false, PauseAction::Pause, false, "", "") == pPause);
    CHECK(NativeSink::buildHint(false, PauseAction::Play, false, "", "") == pPlay);
    // idle: non-skippable + none (only the input switch, or nothing with one input)
    CHECK(NativeSink::buildHint(false, PauseAction::None, true, "", "") == NativeSink::kHintInputOnly);
    CHECK(NativeSink::buildHint(false, PauseAction::None, false, "", "").empty());
    // wheel-hint.txt override: a complete replacement when skippable (picked by input count)
    CHECK(NativeSink::buildHint(true, PauseAction::Pause, true, "CustomMulti", "CustomSingle") == "CustomMulti");
    CHECK(NativeSink::buildHint(true, PauseAction::Pause, false, "CustomMulti", "CustomSingle") == "CustomSingle");
    CHECK(NativeSink::buildHint(true, PauseAction::None, true, "CustomMulti", "") == "CustomMulti");
    CHECK(NativeSink::buildHint(true, PauseAction::None, false, "", "CustomSingle") == "CustomSingle");
    // ...but never when not skippable: no Skip resurrection on DLNA or idle Spotify
    CHECK(NativeSink::buildHint(false, PauseAction::None, true, "CustomMulti", "CustomSingle") ==
          NativeSink::kHintInputOnly);
    CHECK(NativeSink::buildHint(false, PauseAction::None, false, "CustomMulti", "CustomSingle").empty());
    CHECK(NativeSink::buildHint(false, PauseAction::Pause, true, "CustomMulti", "CustomSingle") ==
          pPause + "   ~INPUT_SCRIPT_LT~+~INPUT_SCRIPT_RT~ Input");
    CHECK(NativeSink::buildHint(false, PauseAction::Play, false, "CustomMulti", "CustomSingle") == pPlay);
  }

  // HintMode through buildHint: Always is the five-argument form, Auto starts expanded (as Always),
  // Minimal is compact (Input drops out next to a Skip or Pause), Off gives nothing at all.
  {
    using sr::HintMode;
    using sr::PauseAction;
    const std::string pPause = "~INPUT_SCRIPT_RUP~ Pause";
    CHECK(NativeSink::buildHint(true, PauseAction::Pause, true, "", "") ==
          NativeSink::buildHint(true, PauseAction::Pause, true, "", "", HintMode::Always));
    // skippable + pause + multi input
    CHECK(NativeSink::buildHint(true, PauseAction::Pause, true, "", "", HintMode::Always) ==
          pPause + "   ~INPUT_SCRIPT_LT~/~INPUT_SCRIPT_RT~ Skip   ~INPUT_SCRIPT_LT~+~INPUT_SCRIPT_RT~ Input");
    CHECK(NativeSink::buildHint(true, PauseAction::Pause, true, "", "", HintMode::Auto) ==
          NativeSink::buildHint(true, PauseAction::Pause, true, "", "", HintMode::Always));
    CHECK(NativeSink::buildHint(true, PauseAction::Pause, true, "", "", HintMode::Minimal) ==
          pPause + "   ~INPUT_SCRIPT_LT~/~INPUT_SCRIPT_RT~ Skip");
    CHECK(NativeSink::buildHint(true, PauseAction::Pause, true, "", "", HintMode::Off).empty());
    // skippable, no pause, multi input
    CHECK(NativeSink::buildHint(true, PauseAction::None, true, "", "", HintMode::Always) == NativeSink::kHintInputs);
    CHECK(NativeSink::buildHint(true, PauseAction::None, true, "", "", HintMode::Auto) == NativeSink::kHintInputs);
    CHECK(NativeSink::buildHint(true, PauseAction::None, true, "", "", HintMode::Minimal) == NativeSink::kHintSkip);
    CHECK(NativeSink::buildHint(true, PauseAction::None, true, "", "", HintMode::Off).empty());
    // not skippable (idle Spotify, DLNA), multi input: the input switch alone
    CHECK(NativeSink::buildHint(false, PauseAction::None, true, "", "", HintMode::Always) == NativeSink::kHintInputOnly);
    CHECK(NativeSink::buildHint(false, PauseAction::None, true, "", "", HintMode::Minimal) == NativeSink::kHintInputOnly);
    CHECK(NativeSink::buildHint(false, PauseAction::None, true, "", "", HintMode::Off).empty());
    // not skippable, pause, multi input: compact keeps the pause only
    CHECK(NativeSink::buildHint(false, PauseAction::Pause, true, "", "", HintMode::Always) ==
          pPause + "   ~INPUT_SCRIPT_LT~+~INPUT_SCRIPT_RT~ Input");
    CHECK(NativeSink::buildHint(false, PauseAction::Pause, true, "", "", HintMode::Minimal) == pPause);
    // a custom line replaces the hint in every mode but Off, and only while skippable
    CHECK(NativeSink::buildHint(true, PauseAction::Pause, true, "CustomMulti", "CustomSingle", HintMode::Minimal) ==
          "CustomMulti");
    CHECK(NativeSink::buildHint(true, PauseAction::Pause, false, "CustomMulti", "CustomSingle", HintMode::Auto) ==
          "CustomSingle");
    CHECK(NativeSink::buildHint(true, PauseAction::Pause, true, "CustomMulti", "CustomSingle", HintMode::Off).empty());
    CHECK(NativeSink::buildHint(false, PauseAction::None, true, "CustomMulti", "CustomSingle", HintMode::Minimal) ==
          NativeSink::kHintInputOnly);
  }
  {  // setHintMode / hintMode / hint, and the bool setHint: on = Always, off = Off; the default is Auto
    using sr::HintMode;
    FakeKernel kh;
    FakeGame gh(kh);
    setupGame(gh, kh);
    NativeSink sh(gh, kh, sigs());
    CHECK(sh.hintMode() == HintMode::Auto && sh.hint());
    sh.setHintMode(HintMode::Minimal);
    CHECK(sh.hintMode() == HintMode::Minimal && sh.hint());
    sh.setHintMode(HintMode::Always);
    CHECK(sh.hintMode() == HintMode::Always && sh.hint());
    sh.setHintMode(HintMode::Off);
    CHECK(sh.hintMode() == HintMode::Off && !sh.hint());
    sh.setHint(true);
    CHECK(sh.hintMode() == HintMode::Always && sh.hint());
    sh.setHint(false);
    CHECK(sh.hintMode() == HintMode::Off && !sh.hint());
    sh.setHintMode(HintMode::Auto);
    CHECK(sh.hintMode() == HintMode::Auto && sh.hint());
    sh.setHintMode(static_cast<HintMode>(7));  // out of range: clamped to Always
    CHECK(sh.hintMode() == HintMode::Always);
  }

  // the placement rule reproduces the live-tested addresses
  CHECK(NativeSink::gapFor(BSS_END) == 0xE7C5D00);
  CHECK(NativeSink::gapFor(BSS_END, 0) == 0xE7C5D00 && NativeSink::gapFor(BSS_END, 1) == 0xE7C5B00 &&
        NativeSink::gapFor(BSS_END, 2) == 0xE7C5F00 && NativeSink::gapFor(BSS_END, 3) == 0xE7C5800 &&
        NativeSink::gapFor(BSS_END, 4) == 0xE7C7000 && NativeSink::gapFor(BSS_END, 5) == 0xE7C7200);
  CHECK(NativeSink::blockFor(BSS_END) == 0xE880000);
  CHECK(NativeSink::blockFor(BSS_END, 1) == 0xE8C0000 && NativeSink::blockFor(BSS_END, 3) == 0xE940000);

  // the RELRO windows: wholly inside the padding, none overlapping another, audited bss end only
  for (int i = NativeSink::kBssGapChoices; i < NativeSink::kGapChoices; ++i) {
    const uint64_t w = NativeSink::gapFor(BSS_END, i);
    CHECK(w >= NativeSink::kRelroFileEnd && w + 0x100 <= NativeSink::kRelroMapEnd);
    for (int j = i + 1; j < NativeSink::kGapChoices; ++j) {
      const uint64_t o = NativeSink::gapFor(BSS_END, j);
      CHECK(w + 0x100 <= o || o + 0x100 <= w);
    }
  }
  CHECK(NativeSink::gapFor(BSS_END + 0x100, 6) == 0);

  FakeKernel k;
  FakeGame g(k);
  setupGame(g, k);
  PcmPipeline pipe(48000, {48000, 2});
  NativeSink s(g, k, sigs());
  fakeTime(s);
  CHECK(s.prepare(pipe));  // no thread: stepped by hand below

  // install: bootstrap ran once, slot restored to it then pointed at the mixer, gap cleaned
  double t = 100;
  s.step(t);
  CHECK(s.installed());
  CHECK(g.bootRuns == 1);
  CHECK(k.prot[BLK] == 7);
  CHECK(k.prot[GAP] == 3);
  {
    uint8_t gap[sizeof kBoot], zero[sizeof kBoot] = {};
    g.read(GAP, gap, sizeof gap);
    CHECK(!std::memcmp(gap, zero, sizeof gap));
  }
  CHECK(g.get<uint64_t>(B + VT) == BLK);
  std::vector<uint8_t> code(sizeof kMixer);
  g.read(BLK, code.data(), code.size());
  CHECK(!std::memcmp(code.data(), kMixer, sizeof kMixer));
  CHECK(g.get<uint64_t>(BLK + 0x1000) == B + GEN);    // old
  CHECK(g.get<uint32_t>(BLK + 0x1000 + 0x20) == 52);  // target from the station list
  CHECK(g.get<uint32_t>(BLK + 0x1000 + 0x44) == 1);   // enabled

  // ring feed: 0.2 s of audio in the pipeline -> written to the game ring, wpos follows
  std::vector<int16_t> pcm(9600 * 2);
  for (size_t i = 0; i < pcm.size(); ++i) pcm[i] = int16_t(i % 1000);
  CHECK(pipe.pushInput(reinterpret_cast<const uint8_t*>(pcm.data()), pcm.size() * 2) == pcm.size() * 2);
  s.step(t += 0.01);
  const uint32_t w1 = g.get<uint32_t>(BLK + 0x1000 + 0x24);
  CHECK(w1 >= 9000);
  CHECK(g.get<int16_t>(BLK + 0x4000 + 4 * 10) == pcm[20]);

  // the game consumes; a flush (skip) drops what is queued: wpos = rpos
  g.put<uint32_t>(BLK + 0x1000 + 0x28, 4096);
  pipe.requestFlush();
  s.step(t += 0.01);
  CHECK(g.get<uint32_t>(BLK + 0x1000 + 0x24) == 4096);

  // another hook that took our mixer as its original (keeps calling us): we stay behind it
  const uint64_t eng = 0x1100000000ull;
  s.step(t += 1.1);  // baselines
  g.put<uint64_t>(B + VT, B + 0xE802800);
  for (int i = 0; i < 3; ++i) {
    g.put<uint32_t>(BLK + 0x1000 + 0x34, g.get<uint32_t>(BLK + 0x1000 + 0x34) + 188);  // calls
    g.put<uint32_t>(eng + TICK, g.get<uint32_t>(eng + TICK) + 188);
    s.step(t += 1.1);
  }
  CHECK(g.get<uint64_t>(B + VT) == B + 0xE802800);  // no loop made
  CHECK(g.get<uint64_t>(BLK + 0x1000) == B + GEN);

  // a hook that bypasses us (the mixer ticks, our calls don't): chain in front of it
  g.put<uint32_t>(eng + TICK, g.get<uint32_t>(eng + TICK) + 188);
  s.step(t += 1.1);
  CHECK(g.get<uint64_t>(B + VT) == BLK);
  CHECK(g.get<uint64_t>(BLK + 0x1000) == B + 0xE802800);

  // ...but not while the game is paused (nothing ticks): wait
  g.put<uint64_t>(B + VT, B + 0xE802900);
  s.step(t += 1.1);
  s.step(t += 1.1);
  CHECK(g.get<uint64_t>(B + VT) == B + 0xE802900);
  g.put<uint64_t>(B + VT, BLK);  // (put back for what follows)
  g.put<uint64_t>(BLK + 0x1000, B + GEN);
  s.step(t += 1.1);

  // the game restarts (new pid, fresh memory): a new block in the new process
  g.pid_ = 101;
  g.mem_.clear();
  setupGame(g, k);
  s.step(t += 0.01);
  s.step(t += 3.1);
  CHECK(s.installed());
  CHECK(g.bootRuns == 2);
  CHECK(g.get<uint64_t>(B + VT) == BLK);

  // uninstall: old pointer back, mixer disabled, block kept
  s.uninstall();
  CHECK(g.get<uint64_t>(B + VT) == B + GEN);
  CHECK(g.get<uint32_t>(BLK + 0x1000 + 0x44) == 0);
  CHECK(k.prot[BLK] == 7);
  CHECK(!s.installed());

  // a new payload run in the same game: reuses the block, no bootstrap
  {
    NativeSink s2(g, k, sigs());
    fakeTime(s2);
    PcmPipeline p2(48000, {48000, 2});
    CHECK(s2.prepare(p2));
    s2.step(200);
    CHECK(s2.installed());
    CHECK(g.bootRuns == 2);
    CHECK(g.get<uint64_t>(B + VT) == BLK);
    CHECK(g.get<uint32_t>(BLK + 0x1000 + 0x44) == 1);
    // ...and a third run while that mixer is still installed (s2 died without uninstalling):
    // unhook it first, then reinstall, still chained to GenerateFrame (not to itself)
    NativeSink s3(g, k, sigs());
    fakeTime(s3);
    PcmPipeline p3(48000, {48000, 2});
    CHECK(s3.prepare(p3));
    s3.step(300);
    CHECK(s3.installed());
    CHECK(g.get<uint64_t>(BLK + 0x1000) == B + GEN);
    CHECK(g.get<uint64_t>(B + VT) == BLK);
    s3.uninstall();
  }

  // Another mod's hook started while our mixer was in the slot and chained to it (slot = its hook,
  // which calls our block). A new run must stay behind it, never point the slot at us (a loop).
  {
    const uint64_t otherHook = B + 0xE802800;
    g.put<uint64_t>(B + VT, otherHook);
    CHECK(g.get<uint64_t>(BLK + 0x1000) == B + GEN);   // our mixer still chains to GenerateFrame
    CHECK(g.get<uint32_t>(BLK + 0x1000 + 0x44) == 0);  // disabled by the uninstall
    NativeSink s4(g, k, sigs());
    s4.mapper().setTime([] { return g_clock; }, [&](double d) {
      g_clock += d;
      g.put<uint32_t>(BLK + 0x1000 + 0x34, g.get<uint32_t>(BLK + 0x1000 + 0x34) + 57);  // the other hook calls us
    });
    PcmPipeline p4(48000, {48000, 2});
    CHECK(s4.prepare(p4));
    s4.step(350);
    CHECK(s4.installed());
    CHECK(g.get<uint64_t>(B + VT) == otherHook);           // slot untouched
    CHECK(g.get<uint64_t>(BLK + 0x1000) == B + GEN);    // chain untouched (no loop)
    CHECK(g.get<uint32_t>(BLK + 0x1000 + 0x44) == 1);   // enabled again
    CHECK(g.get<uint32_t>(BLK + 0x1000 + 0x20) == 52);  // target
    // and it keeps feeding the ring from there
    std::vector<int16_t> pcm2(4800 * 2, 7);
    CHECK(p4.pushInput(reinterpret_cast<const uint8_t*>(pcm2.data()), pcm2.size() * 2) == pcm2.size() * 2);
    s4.step(350.01);
    CHECK(g.get<uint32_t>(BLK + 0x1000 + 0x24) > g.get<uint32_t>(BLK + 0x1000 + 0x28));
    s4.uninstall();
    CHECK(g.get<uint64_t>(B + VT) == otherHook);
    CHECK(g.get<uint32_t>(BLK + 0x1000 + 0x44) == 0);
    g.put<uint64_t>(B + VT, B + GEN);
  }

  const std::string takeoverSigs =
      "radio_mgr.wheel=0x964\nradio_mgr.callbacks=0xd78\nstation_current_track=0x1b482b0\n"
      "text_store.count=0xa0000\ntext_store.bitmap=0xa0008\ntext_store.pool=0xa0010\n"
      "text_store.stride=0xa0018\npad0=0xadb0000\npad.held=0x30\ncallback_vtable=0xa2ee5a8\n"
      "radio_mgr.list_dirty=0x978\nstation.reception=0x64c\n"
      "emitter.veh_vtable=0xa350fa0\nemitter.veh_evict=0x1715b40\n"
      "emitter.port_vtable=0xa350d40\nemitter.port_evict=0x4514e80\nemitter.evict_slot=0x20\n"
      "check.0xa350fa0=0x1715b40\ncheck.0xa350fa8=0x1715b48\ncheck.0xa350fb0=0x1715b50\ncheck.0xa350fb8=0x1715b58\n"
      "check.0xa350d40=0x4514e80\ncheck.0xa350d48=0x4514e88\ncheck.0xa350d50=0x4514e90\ncheck.0xa350d58=0x4514e98\n";
  const char* tunedSig = "radio_mgr.tuned=0xf68\n";
  const char* textVtableSig = "text_object_vtable=0xa3b7d20\n";
  for (const auto& values : {std::string{}, takeoverSigs + tunedSig, takeoverSigs + textVtableSig}) {
    // Missing the takeover signatures, or either new value on its own: refuses to start, writes nothing.
    FakeKernel k12;
    FakeGame g12(k12);
    setupGame(g12, k12);
    NativeSink s12(g12, k12, sigs(values));
    s12.setTakeover(true);
    PcmPipeline p12(48000, {48000, 2});
    const int w = g12.writes;
    CHECK(!s12.prepare(p12) && g12.writes == w);
  }
  {  // takeover on with all values: the mixer still installs; the takeover waits (no text store
     // in this fake game) and its undo on uninstall leaves the game's slot as it was
    FakeKernel k13;
    FakeGame g13(k13);
    setupGame(g13, k13);
    NativeSink s13(g13, k13, sigs(takeoverSigs + tunedSig + textVtableSig));
    fakeTime(s13);
    s13.setTakeover(true);
    PcmPipeline p13(48000, {48000, 2});
    CHECK(s13.prepare(p13));
    s13.step(1200);
    s13.step(1203.1);
    CHECK(s13.installed());
    s13.onNowPlaying({"Song", "Artist", "", "", "id", 0});
    s13.step(1205);
    CHECK(s13.takeoverStatus() == StationTakeover::Status::Waiting);
    s13.uninstall();
    CHECK(g13.get<uint64_t>(B + VT) == B + GEN);
  }
  {  // live setters: volume/hint getters, and setLiveLabel/setWheelIcon toggled while running:
     // the sink thread applies each change in step() (WheelRefresh recreated or dropped, the
     // icon restored or re-triggered) without a restart. The takeover waits in this fake game
     // (no text store), so no icon is built; the getters and the steps are what is checked.
    FakeKernel k31;
    FakeGame g31(k31);
    setupGame(g31, k31);
    const std::string liveSigs = takeoverSigs + tunedSig + textVtableSig +
        "script_events=0xa0000\nradio_mgr.ui=0xb0000\nradio_mgr.ui_count=0xb0008\n"
        "icon_index.buckets=0xb0010\nicon_index.counts=0xb0018\nicon_index.pages=0xb0020\n"
        "icon_slots=0xb0028\nicon_texture_vtable=0xa3b7d20\n";
    NativeSink s31(g31, k31, sigs(liveSigs));
    fakeTime(s31);
    s31.setTakeover(true);
    CHECK(s31.liveLabel() == int(WheelRefresh::Mode::On) && s31.wheelIcon() && s31.volume() == 100 && s31.hint());
    s31.setVolume(73);
    CHECK(s31.volume() == 73);
    s31.setVolume(999);
    CHECK(s31.volume() == 100);
    s31.setHint(false);
    CHECK(!s31.hint());
    s31.setHint(true);
    CHECK(s31.hint());
    s31.setLiveLabel(WheelRefresh::Mode::Off);
    s31.setWheelIcon(false);
    CHECK(s31.liveLabel() == int(WheelRefresh::Mode::Off) && !s31.wheelIcon());
    PcmPipeline p31(48000, {48000, 2});
    CHECK(s31.prepare(p31));  // icon/live-label sigs resolve even starting Off
    s31.step(4000);
    s31.step(4003.1);
    CHECK(s31.installed());
    s31.setLiveLabel(WheelRefresh::Mode::Watch);
    CHECK(s31.liveLabel() == int(WheelRefresh::Mode::Watch));
    s31.step(4003.2);
    s31.setLiveLabel(WheelRefresh::Mode::On);
    s31.step(4003.3);
    s31.setLiveLabel(WheelRefresh::Mode::Off);
    s31.step(4003.4);
    CHECK(s31.liveLabel() == int(WheelRefresh::Mode::Off));
    s31.setWheelIcon(true);
    CHECK(s31.wheelIcon());
    s31.step(4003.5);
    s31.setWheelIcon(false);
    CHECK(!s31.wheelIcon());
    s31.step(4003.6);
    s31.setIcon(true);  // the original setter spelling, same switch
    CHECK(s31.wheelIcon());
    s31.step(4003.7);
    CHECK(s31.takeoverStatus() == StationTakeover::Status::Waiting);
    s31.uninstall();
    CHECK(g31.get<uint64_t>(B + VT) == B + GEN);
  }
  {  // missing icon/live-label signatures: still installs and takes over (they are optional),
     // and toggling them on steps harmlessly (nothing is built without the signatures)
    FakeKernel k32;
    FakeGame g32(k32);
    setupGame(g32, k32);
    NativeSink s32(g32, k32, sigs(takeoverSigs + tunedSig + textVtableSig));
    fakeTime(s32);
    s32.setTakeover(true);
    s32.setWheelIcon(true);
    s32.setLiveLabel(WheelRefresh::Mode::On);
    PcmPipeline p32(48000, {48000, 2});
    CHECK(s32.prepare(p32));
    s32.step(4100);
    s32.step(4103.1);
    CHECK(s32.installed());
    s32.setWheelIcon(false);
    s32.step(4103.2);
    s32.setWheelIcon(true);
    s32.setLiveLabel(WheelRefresh::Mode::Off);
    s32.step(4103.3);
    s32.setLiveLabel(WheelRefresh::Mode::On);
    s32.step(4103.4);
    s32.uninstall();
    CHECK(g32.get<uint64_t>(B + VT) == B + GEN);
  }
  {  // settings forwarding: an AirPlay Input edit in the fake game reaches the settings
     // callback (true, then false) with kChangedAirPlayInput set. The menu entries are
     // fabricated just past our block (within rel32 reach of the stub); install and step
     // only poll the shared state, the stub never runs.
    FakeKernel ks;
    FakeGame gs(ks);
    setupGame(gs, ks);
    // Fabricated like tests/settings_menu_test.cpp's setupArena (never executed here: only
    // install()'s checks and the host-side poll run): the stock text_lookup prologue (its
    // first 6 bytes) + E9, tab_populate as an E8 -> tab_enum_fn framed by sub/add rsp,8,
    // the row-pool header install parses (stride 0x90, cap 128, used 21, room for 11 rows),
    // nonzero attr hashes, and a full text vtable (slot 2 != 0 is the ready check).
    const uint64_t arena = BLK + 0x50000;
    const uint8_t textHead[9] = {0x55, 0x48, 0x89, 0xE5, 0x41, 0x57, 0x41, 0x5F, 0x5D};
    for (size_t i = 0; i < sizeof textHead; ++i) gs.put<uint8_t>(arena + i, textHead[i]);
    gs.put<uint8_t>(arena + 9, 0xE9);
    gs.put<int32_t>(arena + 10, int32_t(int64_t(arena + 0x100) - int64_t(arena + 9 + 5)));
    const uint8_t sub8[4] = {0x48, 0x83, 0xEC, 0x08};
    for (size_t i = 0; i < sizeof sub8; ++i) gs.put<uint8_t>(arena + 0x2FC + i, sub8[i]);
    gs.put<uint8_t>(arena + 0x300, 0xE8);
    gs.put<int32_t>(arena + 0x301, int32_t(int64_t(arena + 0x220) - int64_t(arena + 0x300 + 5)));
    for (int i = 5; i < 8; ++i) gs.put<uint8_t>(arena + 0x300 + uint64_t(i), 0x90);
    const uint8_t add8ret[5] = {0x48, 0x83, 0xC4, 0x08, 0xC3};
    for (size_t i = 0; i < sizeof add8ret; ++i) gs.put<uint8_t>(arena + 0x308 + i, add8ret[i]);
    gs.put<uint64_t>(arena + 0xB000, arena + 0xB008);
    gs.put<uint64_t>(arena + 0xB008, arena + 0xC000);
    gs.put<uint32_t>(arena + 0xB008 + 8, 0x90);
    gs.put<uint32_t>(arena + 0xB008 + 0xC, 128);
    gs.put<uint32_t>(arena + 0xB008 + 0x10, 21);
    const char* attrNames[13] = {"category", "section", "title", "desc", "sort", "widget", "umin",
                                 "umax", "ustep", "smin", "smax", "sstep", "nosave"};
    for (int i = 0; i < 13; ++i)
      gs.put<uint32_t>(arena + 0xB100 + uint64_t(i) * 4, 0xA0000001u + uint32_t(i) * 0x1111u);
    for (int i = 0; i < 8; ++i)
      gs.put<uint64_t>(B + 0xa3b7d20 + uint64_t(i) * 8, arena + 0xB200 + uint64_t(i) * 8);
    std::string setSigs = takeoverSigs + tunedSig + textVtableSig;
    auto addSig = [&setSigs](const char* name, uint64_t va) {
      char line[256];
      std::snprintf(line, sizeof line, "settings.%s=0x%llx\n", name, (unsigned long long)(va - B));
      setSigs += line;
    };
    addSig("text_lookup", arena);
    addSig("tab_populate", arena + 0x300);
    addSig("tab_enum_fn", arena + 0x220);
    addSig("add_row", arena + 0x400);
    addSig("row_pool", arena + 0xB000);
    addSig("commit_ret", arena + 0xB400);
    addSig("row_vtable", arena + 0xB300);
    setSigs += "settings.tab_hash_off=0x22c\n";
    for (int i = 0; i < 13; ++i) {
      char name[64];
      std::snprintf(name, sizeof name, "attr_%s", attrNames[i]);
      addSig(name, arena + 0xB100 + uint64_t(i) * 4);
    }
    struct Seen {
      std::mutex m;
      std::condition_variable cv;
      std::vector<std::pair<uint32_t, bool>> airplay;
      std::vector<std::pair<uint32_t, int32_t>> gains;  // (mask, airplayBoostDb) per AirPlay gain edit
      bool hostAirplay = false;
      int32_t hostGain = 6;  // SettingsValues' default: what the host holds for the AirPlay gain
    };
    auto seen = std::make_shared<Seen>();
    NativeSink ss(gs, ks, sigs(setSigs));
    fakeTime(ss);
    ss.setTakeover(true);
    ss.setSettingsConfig(
        {}, SettingsValues{},
        [seen] {
          std::lock_guard<std::mutex> l(seen->m);
          SettingsValues v;
          v.airplayInput = seen->hostAirplay;
          v.airplayBoostDb = seen->hostGain;
          return v;
        },
        [seen](const SettingsValues& v, uint32_t mask) {
          std::lock_guard<std::mutex> l(seen->m);
          seen->hostAirplay = v.airplayInput;
          if (mask & SettingsMenu::kChangedAirPlayInput) seen->airplay.push_back({mask, v.airplayInput});
          if (mask & SettingsMenu::kChangedAirPlayBoostDb) {
            seen->hostGain = v.airplayBoostDb;
            seen->gains.push_back({mask, v.airplayBoostDb});
          }
          seen->cv.notify_all();
        });
    PcmPipeline ps(48000, {48000, 2});
    CHECK(ss.prepare(ps));
    const uint64_t dataVa = BLK + SR_OFF_SETTINGS_DATA;
    // The AirPlay Input is row 7 and the AirPlay Gain (dB) row 3 of the Audio tab.
    const uint64_t airplayVa = dataVa + offsetof(SettingsShared, values) + 7 * sizeof(int32_t);
    const uint64_t gainVa = dataVa + offsetof(SettingsShared, values) + 3 * sizeof(int32_t);
    ss.step(10);    // installs the mixer only (step returns right after install)
    ss.step(11.1);  // installs the settings menu; its first poll there sees no edit yet
    CHECK(ss.installed());
    CHECK(gs.get<uint32_t>(dataVa + offsetof(SettingsShared, enabled)) == 1);  // install() accepted the arena
    // The game-side edit must be written AFTER install (install writes the shared state, values
    // included, so an earlier write is overwritten) and queued only once the worker runs
    // (start() clears a queued edit). No fake-time step() is driven from here on: start()'s sink
    // thread polls on the real steady clock (fakeTime only drives BlockMapper), every 0.1 s,
    // well inside waitFor's bound, and a small fake `now` would only fall behind its nextPoll.
    gs.put<uint32_t>(dataVa + offsetof(SettingsShared, audioCalls), 1);
    gs.put<int32_t>(airplayVa, 1);
    CHECK(ss.start(ps));
    auto waitFor = [&seen](size_t n) {
      std::unique_lock<std::mutex> l(seen->m);
      return seen->cv.wait_for(l, std::chrono::seconds(5),
                               [&seen, n] { return seen->airplay.size() >= n; });
    };
    CHECK(waitFor(1));
    {
      std::lock_guard<std::mutex> l(seen->m);
      CHECK(!seen->airplay.empty() && seen->airplay.front().second);
    }
    gs.put<int32_t>(airplayVa, 0);  // live toggle back: the sink thread's next poll queues it
    CHECK(waitFor(2));
    {
      std::lock_guard<std::mutex> l(seen->m);
      CHECK(seen->airplay.size() >= 2 && !seen->airplay[1].second);
    }
    // The AirPlay Gain (dB) row: its edit reaches the settings callback with its own mask bit and
    // the value, without touching the AirPlay Input; the game keeps the value the host stored.
    auto waitGain = [&seen](size_t n) {
      std::unique_lock<std::mutex> l(seen->m);
      return seen->cv.wait_for(l, std::chrono::seconds(5), [&seen, n] { return seen->gains.size() >= n; });
    };
    gs.put<int32_t>(gainVa, -9);
    CHECK(waitGain(1));
    {
      std::lock_guard<std::mutex> l(seen->m);
      CHECK(seen->gains.size() == 1 && seen->gains[0].first == SettingsMenu::kChangedAirPlayBoostDb);
      CHECK(seen->gains.size() == 1 && seen->gains[0].second == -9);
      CHECK(seen->airplay.size() == 2);
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(250));  // a few polls: no write-back
    CHECK(gs.get<int32_t>(gainVa) == -9);
    {
      std::lock_guard<std::mutex> l(seen->m);
      CHECK(seen->gains.size() == 1);
    }
    ss.stop();
  }
  // Something else is mapped at our address: never touched; the next slot instead, and a later
  // run finds our block there (by its tag), not the other mapping.
  {
    const uint64_t BLK1 = B + NativeSink::blockFor(BSS_END, 1);
    FakeKernel k14;
    FakeGame g14(k14);
    setupGame(g14, k14);
    k14.prot[BLK] = 3;
    g14.put<uint64_t>(BLK + 0x1000, 0x1234);  // someone else's data
    NativeSink s14(g14, k14, sigs());
    fakeTime(s14);
    PcmPipeline p14(48000, {48000, 2});
    CHECK(s14.prepare(p14));
    s14.step(1300);
    CHECK(s14.installed() && g14.get<uint64_t>(B + VT) == BLK1 && g14.bootRuns == 1);
    CHECK(k14.prot[BLK] == 3 && g14.get<uint64_t>(BLK + 0x1000) == 0x1234 && g14.get<uint64_t>(BLK) == 0);
    CHECK(k14.prot[BLK1] == 7 && g14.get<uint64_t>(BLK1 + NativeSink::kOffTag + 8) == BLK1);
    s14.uninstall();
    NativeSink s15(g14, k14, sigs());
    fakeTime(s15);
    PcmPipeline p15(48000, {48000, 2});
    CHECK(s15.prepare(p15));
    s15.step(1400);
    CHECK(s15.installed() && g14.bootRuns == 1 && g14.get<uint64_t>(B + VT) == BLK1);
    // a run that died with its mixer in the slot, at the fallback: unhooked, then reused
    NativeSink s16(g14, k14, sigs());
    fakeTime(s16);
    PcmPipeline p16(48000, {48000, 2});
    CHECK(s16.prepare(p16));
    s16.step(1500);
    CHECK(s16.installed() && g14.get<uint64_t>(BLK1 + 0x1000) == B + GEN && g14.get<uint64_t>(B + VT) == BLK1);
    s16.uninstall();
    CHECK(g14.get<uint64_t>(BLK + 0x1000) == 0x1234);
  }
  // The station listed before it has a sound id (0xFFFF, early in a game start): no install until
  // it has one; a later change of the id moves the mixer's target along.
  {
    FakeKernel k20;
    FakeGame g20(k20);
    setupGame(g20, k20);
    const uint64_t st1 = 0x1000000000ull + 0x3000;
    g20.put<uint16_t>(st1 + 8, 0xFFFF);
    NativeSink s20(g20, k20, sigs());
    fakeTime(s20);
    PcmPipeline p20(48000, {48000, 2});
    CHECK(s20.prepare(p20));
    s20.step(1900);
    CHECK(!s20.installed() && g20.bootRuns == 0 && g20.get<uint64_t>(B + VT) == B + GEN);
    g20.put<uint16_t>(st1 + 8, 52);
    s20.step(1931);
    CHECK(s20.installed() && g20.get<uint32_t>(BLK + 0x1000 + 0x20) == 52);
    g20.put<uint16_t>(st1 + 8, 61);
    s20.step(1933);
    CHECK(g20.get<uint32_t>(BLK + 0x1000 + 0x20) == 61);
    s20.uninstall();
  }
  // A station that disappears from the radio list for 3 consecutive 1 s checks: the mixer
  // target is cleared to the non-matching sentinel 0xFFFF (a reassigned sound id is not hijacked
  // during a radio reload), and the new id is followed once the station reappears.
  {
    FakeKernel k35;
    FakeGame g35(k35);
    setupGame(g35, k35);
    const uint64_t st1 = 0x1000000000ull + 0x3000;
    const uint64_t a1 = 0x1000000000ull + 0x5000;
    NativeSink s35(g35, k35, sigs());
    fakeTime(s35);
    PcmPipeline p35(48000, {48000, 2});
    CHECK(s35.prepare(p35));
    s35.step(2000);
    CHECK(s35.installed() && g35.get<uint32_t>(BLK + 0x1000 + 0x20) == 52);
    g35.put<uint32_t>(a1 + 8, 0x12345678);  // station gone from the list
    s35.step(2001);
    s35.step(2002);
    CHECK(g35.get<uint32_t>(BLK + 0x1000 + 0x20) == 52);  // 2 misses: still the old target
    g35.put<uint32_t>(a1 + 8, 0xFD094486u);  // a valid id resets the miss counter
    s35.step(2003);
    CHECK(g35.get<uint32_t>(BLK + 0x1000 + 0x20) == 52);
    g35.put<uint32_t>(a1 + 8, 0x12345678);
    s35.step(2004);
    s35.step(2005);
    CHECK(g35.get<uint32_t>(BLK + 0x1000 + 0x20) == 52);
    s35.step(2006);  // third consecutive miss: sentinel 0xFFFF
    CHECK(g35.get<uint32_t>(BLK + 0x1000 + 0x20) == 0xFFFF);
    g35.put<uint32_t>(a1 + 8, 0xFD094486u);
    g35.put<uint16_t>(st1 + 8, 77);  // comes back with a different sound id
    s35.step(2007);
    CHECK(g35.get<uint32_t>(BLK + 0x1000 + 0x20) == 77);
    s35.uninstall();
  }
  // A transient failure of the sentinel write on the 3rd miss does not restart the 3-miss grace
  // period: the 4th 1 s check retries the sentinel 0xFFFF write immediately.
  {
    FakeKernel k36;
    FakeGame g36(k36);
    setupGame(g36, k36);
    const uint64_t a1 = 0x1000000000ull + 0x5000;
    NativeSink s36(g36, k36, sigs());
    fakeTime(s36);
    PcmPipeline p36(48000, {48000, 2});
    CHECK(s36.prepare(p36));
    s36.step(2050);
    CHECK(s36.installed() && g36.get<uint32_t>(BLK + 0x1000 + 0x20) == 52);
    g36.put<uint32_t>(a1 + 8, 0x12345678);  // station gone from the list
    s36.step(2051);
    s36.step(2052);
    CHECK(g36.get<uint32_t>(BLK + 0x1000 + 0x20) == 52);  // 2 misses: still the old target
    g36.failWriteOnce.insert(BLK + 0x1000 + 0x20);  // the 3rd-miss sentinel write fails
    s36.step(2053);
    CHECK(g36.get<uint32_t>(BLK + 0x1000 + 0x20) == 52);  // not cleared yet
    s36.step(2054);  // the next 1 s check retries immediately and writes 0xFFFF
    CHECK(g36.get<uint32_t>(BLK + 0x1000 + 0x20) == 0xFFFF);
    s36.uninstall();
  }
  // A block from before the tag (our mixer code + state, no tag): still ours, reused and tagged.
  {
    FakeKernel k17;
    FakeGame g17(k17);
    setupGame(g17, k17);
    k17.prot[BLK] = 7;
    for (size_t i = 0; i < sizeof kMixer; ++i) g17.put<uint8_t>(BLK + i, kMixer[i]);
    g17.put<uint64_t>(BLK + 0x1000 + 0x08, B + 0xDD42B98);  // MixerState.mixer
    g17.put<uint64_t>(BLK + 0x1000 + 0x10, B + ENGINE);     // MixerState.engine
    NativeSink s17(g17, k17, sigs());
    fakeTime(s17);
    PcmPipeline p17(48000, {48000, 2});
    CHECK(s17.prepare(p17));
    s17.step(1600);
    CHECK(s17.installed() && g17.bootRuns == 0 && g17.get<uint64_t>(B + VT) == BLK &&
          g17.get<uint64_t>(BLK + NativeSink::kOffTag + 8) == BLK);
    s17.uninstall();
  }
  // A crashed partial install (state points at the game's mixer and engine, mixer code zeroed,
  // no tag): not ours; the block is skipped and left alone (isOurBlock's fallback needs the bytes).
  {
    FakeKernel k33;
    FakeGame g33(k33);
    setupGame(g33, k33);
    k33.prot[BLK] = 7;
    g33.put<uint64_t>(BLK + NativeSink::kOffState + 0x08, B + 0xDD42B98);  // MixerState.mixer
    g33.put<uint64_t>(BLK + NativeSink::kOffState + 0x10, B + ENGINE);     // MixerState.engine
    NativeSink s33(g33, k33, sigs());
    fakeTime(s33);
    PcmPipeline p33(48000, {48000, 2});
    CHECK(s33.prepare(p33));
    s33.step(2600);
    const uint64_t BLK1 = B + NativeSink::blockFor(BSS_END, 1);
    CHECK(s33.installed() && g33.bootRuns == 1 && g33.get<uint64_t>(B + VT) == BLK1);
    CHECK(k33.prot[BLK] == 7 && g33.get<uint64_t>(BLK) == 0);  // the partial block left alone
    CHECK(g33.get<uint64_t>(BLK + NativeSink::kOffTag + 8) == 0);
    s33.uninstall();
  }
  // Fresh install order: mixer code write, state write, then the tag write (after the state
  // readback), and only then the slot-0 publish; no premature tag write before the mixer code.
  {
    FakeKernel k34;
    FakeGame g34(k34);
    setupGame(g34, k34);
    NativeSink s34(g34, k34, sigs());
    fakeTime(s34);
    PcmPipeline p34(48000, {48000, 2});
    CHECK(s34.prepare(p34));
    s34.step(2700);
    CHECK(s34.installed());
    const auto& log = g34.writeLog();
    const size_t none = size_t(-1);
    size_t mixerW = none, stateW = none, tagW = none, slotW = none;
    int tagCount = 0;
    for (size_t i = 0; i < log.size(); ++i) {
      const auto& w = log[i];
      if (w.addr == BLK && w.size == sizeof kMixer && mixerW == none) mixerW = i;
      if (w.addr == BLK + NativeSink::kOffState && stateW == none) stateW = i;
      if (w.addr == BLK + NativeSink::kOffTag) {
        if (w.size == 16) tagW = i;
        ++tagCount;
      }
      if (w.addr == B + VT && w.size == 8) slotW = i;  // the last is the publish (earlier: bootstrap)
    }
    CHECK(mixerW != none && stateW != none && tagW != none && slotW != none);
    CHECK(tagCount == 1 && mixerW < stateW && stateW < tagW && tagW < slotW);
    CHECK(log[mixerW].step < log[stateW].step && log[stateW].step < log[tagW].step && log[tagW].step < log[slotW].step);
    s34.uninstall();
  }
  // The game's mmap refuses an address that looked free (taken in between): the next one.
  {
    FakeKernel k18;
    FakeGame g18(k18);
    setupGame(g18, k18);
    g18.refuseMap.insert(BLK);
    NativeSink s18(g18, k18, sigs());
    fakeTime(s18);
    PcmPipeline p18(48000, {48000, 2});
    CHECK(s18.prepare(p18));
    s18.step(1700);
    CHECK(s18.installed() && g18.bootRuns == 2 && g18.get<uint64_t>(B + VT) == B + NativeSink::blockFor(BSS_END, 1));
    CHECK(g18.get<uint32_t>(GAP) == 0 && k18.prot[GAP] == 3);
    s18.uninstall();
  }
  // Every address taken by something else: no bootstrap, nothing written.
  {
    FakeKernel k19;
    FakeGame g19(k19);
    setupGame(g19, k19);
    for (int i = 0; i < NativeSink::kBlockChoices; ++i) k19.prot[B + NativeSink::blockFor(BSS_END, i)] = 3;
    NativeSink s19(g19, k19, sigs());
    fakeTime(s19);
    PcmPipeline p19(48000, {48000, 2});
    CHECK(s19.prepare(p19));
    s19.step(1800);
    CHECK(!s19.installed() && g19.bootRuns == 0 && g19.get<uint64_t>(B + VT) == B + GEN);
    for (int i = 0; i < NativeSink::kBlockChoices; ++i) CHECK(k19.prot[B + NativeSink::blockFor(BSS_END, i)] == 3);
  }

  // Off air + FLUSH deadlock: the station stalls (rpos stops with a full ring), a skip FLUSHes
  // the game ring (wpos = rpos, empty), and when the station plays again the game's mixer runs
  // our player and counts ticks/underruns without advancing rpos. The next step must clear off
  // air from the mixer's tick counter and resume writing frames, not stay stuck draining forever;
  // a hits bump alone (second-owner silence, null engine/pool) must NOT wake the sink.
  {
    FakeKernel k37;
    FakeGame g37(k37);
    setupGame(g37, k37);
    NativeSink s37(g37, k37, sigs());
    fakeTime(s37);
    PcmPipeline p37(48000, {48000, 2});
    CHECK(s37.prepare(p37));
    s37.step(2800);
    CHECK(s37.installed());
    std::vector<int16_t> pcm37(9600 * 2);
    for (size_t i = 0; i < pcm37.size(); ++i) pcm37[i] = int16_t(i % 1000);
    CHECK(p37.pushInput(reinterpret_cast<const uint8_t*>(pcm37.data()), pcm37.size() * 2) == pcm37.size() * 2);
    s37.step(2800.01);  // fills the game ring; rpos stays 0
    const uint32_t w37 = g37.get<uint32_t>(BLK + NativeSink::kOffState + offsetof(MixerState, wpos));
    CHECK(w37 == 9600);
    // normal play had already reached our mixer before the station went off air
    g37.put<uint32_t>(BLK + NativeSink::kOffState + offsetof(MixerState, hits), 50);
    g37.put<uint32_t>(BLK + NativeSink::kOffState + offsetof(MixerState, ticks), 50);
    s37.step(2802);  // rpos stalled with >= kHighWater/2 queued for > 1.5 s: off air, ticks snapshotted
    CHECK(s37.offAir());
    // a skip while off air FLUSHes the empty ring: wpos = rpos = 0; still off air (no new tick)
    p37.requestFlush();
    s37.step(2802.1);
    CHECK(s37.offAir());
    CHECK(g37.get<uint32_t>(BLK + NativeSink::kOffState + offsetof(MixerState, wpos)) == 0);
    // hits alone advancing must not clear off air: ticks only moves when our player is reached
    g37.put<uint32_t>(BLK + NativeSink::kOffState + offsetof(MixerState, hits), 51);
    s37.step(2802.15);
    CHECK(s37.offAir());
    CHECK(g37.get<uint32_t>(BLK + NativeSink::kOffState + offsetof(MixerState, wpos)) == 0);
    // the mixer runs our player on return (hits/ticks/under advance) but rpos cannot move
    g37.put<uint32_t>(BLK + NativeSink::kOffState + offsetof(MixerState, hits), 52);
    g37.put<uint32_t>(BLK + NativeSink::kOffState + offsetof(MixerState, ticks), 51);
    g37.put<uint32_t>(BLK + NativeSink::kOffState + offsetof(MixerState, under), 1);
    std::vector<int16_t> pcm38(4800 * 2, 9);
    CHECK(p37.pushInput(reinterpret_cast<const uint8_t*>(pcm38.data()), pcm38.size() * 2) == pcm38.size() * 2);
    s37.step(2802.2);  // the new tick wakes the sink and frames flow to the ring again
    CHECK(!s37.offAir());
    CHECK(g37.get<uint32_t>(BLK + NativeSink::kOffState + offsetof(MixerState, rpos)) == 0);
    CHECK(g37.get<uint32_t>(BLK + NativeSink::kOffState + offsetof(MixerState, wpos)) == 4800);
    s37.uninstall();
  }

  // refusals: nothing is left installed or half-written
  {  // the lookup disagrees with the game's imports
    FakeKernel k5;
    FakeGame g5(k5);
    setupGame(g5, k5);
    g5.put<uint64_t>(B + GOT_ERR, 0x800009999);
    NativeSink s5(g5, k5, sigs());
    fakeTime(s5);
    PcmPipeline p5(48000, {48000, 2});
    CHECK(s5.prepare(p5));
    s5.step(500);
    CHECK(!s5.installed());
    CHECK(g5.bootRuns == 0);
    CHECK(g5.get<uint64_t>(B + VT) == B + GEN);
  }
  {  // the first bootstrap window isn't free (another mod uses it): the first RELRO window instead
    FakeKernel k6;
    FakeGame g6(k6);
    setupGame(g6, k6);
    g6.put<uint32_t>(GAP + 0x40, 0xDEADBEEF);
    const uint64_t GAP_RELRO = B + NativeSink::gapFor(BSS_END, NativeSink::kBssGapChoices);
    NativeSink s6(g6, k6, sigs());
    fakeTime(s6);
    PcmPipeline p6(48000, {48000, 2});
    CHECK(s6.prepare(p6));
    s6.step(600);
    CHECK(s6.installed() && g6.bootRuns == 1 && g6.bootGap == GAP_RELRO && g6.get<uint64_t>(B + VT) == BLK);
    CHECK(g6.get<uint32_t>(GAP + 0x40) == 0xDEADBEEF && k6.prot[GAP] == 3);
    CHECK(g6.get<uint64_t>(GAP_RELRO) == 0 && k6.prot[GAP_RELRO] == 3);  // its bootstrap cleaned up
    s6.uninstall();
  }
  {  // the first bootstrap window and every RELRO window in use: the second tail window, last
    FakeKernel k26;
    FakeGame g26(k26);
    setupGame(g26, k26);
    g26.put<uint32_t>(GAP + 0x40, 0xDEADBEEF);
    for (int i = NativeSink::kBssGapChoices; i < NativeSink::kGapChoices; ++i)
      g26.put<uint32_t>(B + NativeSink::gapFor(BSS_END, i) + 0x40, 0x5EED0000u + unsigned(i));
    const uint64_t GAP1 = B + NativeSink::gapFor(BSS_END, 1);
    NativeSink s26(g26, k26, sigs());
    fakeTime(s26);
    PcmPipeline p26(48000, {48000, 2});
    CHECK(s26.prepare(p26));
    s26.step(610);
    CHECK(s26.installed() && g26.bootRuns == 1 && g26.bootGap == GAP1 && g26.get<uint64_t>(B + VT) == BLK);
    CHECK(g26.get<uint32_t>(GAP + 0x40) == 0xDEADBEEF && k26.prot[GAP] == 3);
    for (int i = NativeSink::kBssGapChoices; i < NativeSink::kGapChoices; ++i)
      CHECK(g26.get<uint32_t>(B + NativeSink::gapFor(BSS_END, i) + 0x40) == 0x5EED0000u + unsigned(i) &&
            k26.prot[B + NativeSink::gapFor(BSS_END, i)] == 3);
    CHECK(g26.get<uint64_t>(GAP1) == 0 && k26.prot[GAP1] == 3);  // its bootstrap cleaned up
    s26.uninstall();
  }
  {  // the first bootstrap window is free: it is used, no RELRO window touched
    FakeKernel k27;
    FakeGame g27(k27);
    setupGame(g27, k27);
    NativeSink s27(g27, k27, sigs());
    fakeTime(s27);
    PcmPipeline p27(48000, {48000, 2});
    CHECK(s27.prepare(p27));
    s27.step(620);
    CHECK(s27.installed() && g27.bootRuns == 1 && g27.bootGap == GAP && g27.get<uint64_t>(B + VT) == BLK);
    CHECK(g27.get<uint64_t>(GAP) == 0 && k27.prot[GAP] == 3);  // its bootstrap cleaned up
    for (int i = NativeSink::kBssGapChoices; i < NativeSink::kGapChoices; ++i) {
      const uint64_t w = B + NativeSink::gapFor(BSS_END, i);
      uint8_t bytes[sizeof kBoot], zero[sizeof kBoot] = {};
      g27.read(w, bytes, sizeof bytes);
      CHECK(!std::memcmp(bytes, zero, sizeof bytes) && k27.prot[w] == 3);
    }
    s27.uninstall();
  }
  {  // unchecked signatures: every tail window in use, the RELRO windows free but not candidates
    FakeKernel k28;
    FakeGame g28(k28);
    setupGame(g28, k28);
    for (int i = 0; i < NativeSink::kBssGapChoices; ++i)
      g28.put<uint32_t>(B + NativeSink::gapFor(BSS_END, i) + 8, 0x1234u + i);
    NativeSink s28(g28, k28, std::vector<NativeSink::SigTable>{{"unchecked", sigs("", false)}}, true);
    fakeTime(s28);
    PcmPipeline p28(48000, {48000, 2});
    CHECK(s28.prepare(p28));
    s28.step(630);
    CHECK(!s28.installed() && g28.bootRuns == 0 && g28.get<uint64_t>(B + VT) == B + GEN);
    for (int i = 0; i < NativeSink::kBssGapChoices; ++i)
      CHECK(g28.get<uint32_t>(B + NativeSink::gapFor(BSS_END, i) + 8) == 0x1234u + i);
    for (int i = NativeSink::kBssGapChoices; i < NativeSink::kGapChoices; ++i) {
      const uint64_t w = B + NativeSink::gapFor(BSS_END, i);
      uint8_t bytes[sizeof kBoot], zero[sizeof kBoot] = {};
      g28.read(w, bytes, sizeof bytes);
      CHECK(!std::memcmp(bytes, zero, sizeof bytes) && k28.prot[w] == 3);
    }
  }
  {  // checked signatures naming a different __error GOT: RELRO windows still not candidates.
     // The game's __error pointer sits at that (unaudited) address, so the mapper's GOT
     // cross-check would pass: only resolve()'s audited-address rule keeps RELRO out.
    FakeKernel k29;
    FakeGame g29(k29);
    setupGame(g29, k29);
    g29.put<uint64_t>(B + GOT_ERR + 8, ERR);
    for (int i = 0; i < NativeSink::kBssGapChoices; ++i)
      g29.put<uint32_t>(B + NativeSink::gapFor(BSS_END, i) + 8, 0x1234u + i);
    NativeSink s29(g29, k29, sigs("import.__error=0xa3ea5f8\n"));
    fakeTime(s29);
    PcmPipeline p29(48000, {48000, 2});
    CHECK(s29.prepare(p29));
    s29.step(640);
    CHECK(!s29.installed() && g29.bootRuns == 0 && g29.get<uint64_t>(B + VT) == B + GEN);
    for (int i = 0; i < NativeSink::kBssGapChoices; ++i)
      CHECK(g29.get<uint32_t>(B + NativeSink::gapFor(BSS_END, i) + 8) == 0x1234u + i);
    for (int i = NativeSink::kBssGapChoices; i < NativeSink::kGapChoices; ++i) {
      const uint64_t w = B + NativeSink::gapFor(BSS_END, i);
      uint8_t bytes[sizeof kBoot], zero[sizeof kBoot] = {};
      g29.read(w, bytes, sizeof bytes);
      CHECK(!std::memcmp(bytes, zero, sizeof bytes) && k29.prot[w] == 3);
    }
  }
  {  // every bootstrap window in use: refused before anything is written
    FakeKernel k10;
    FakeGame g10(k10);
    setupGame(g10, k10);
    for (int i = 0; i < NativeSink::kGapChoices; ++i) g10.put<uint32_t>(B + NativeSink::gapFor(BSS_END, i) + 8, 0x1234u + i);
    const int w = g10.writes;
    NativeSink s10(g10, k10, sigs());
    fakeTime(s10);
    PcmPipeline p10(48000, {48000, 2});
    CHECK(s10.prepare(p10));
    s10.step(650);
    CHECK(!s10.installed() && g10.bootRuns == 0 && g10.writes == w && g10.get<uint64_t>(B + VT) == B + GEN);
    for (int i = 0; i < NativeSink::kGapChoices; ++i) CHECK(g10.get<uint32_t>(B + NativeSink::gapFor(BSS_END, i) + 8) == 0x1234u + i);
  }
  {  // no audio calls (game paused): slot restored, gap cleaned, retried later
    FakeKernel k7;
    FakeGame g7(k7);
    setupGame(g7, k7);
    g7.audioRuns = false;
    NativeSink s7(g7, k7, sigs());
    fakeTime(s7);
    PcmPipeline p7(48000, {48000, 2});
    CHECK(s7.prepare(p7));
    s7.step(700);
    CHECK(!s7.installed());
    CHECK(g7.bootRuns == 1);
    CHECK(g7.get<uint64_t>(B + VT) == B + GEN);
    CHECK(g7.get<uint32_t>(GAP) == 0);
    CHECK(k7.prot[GAP] == 3);
    g7.audioRuns = true;
    s7.step(711);
    CHECK(s7.installed());
  }
  {  // no RWX for the gap
    FakeKernel k8;
    FakeGame g8(k8);
    setupGame(g8, k8);
    k8.refuse = true;
    NativeSink s8(g8, k8, sigs());
    fakeTime(s8);
    PcmPipeline p8(48000, {48000, 2});
    CHECK(s8.prepare(p8));
    s8.step(800);
    CHECK(!s8.installed());
    CHECK(g8.bootRuns == 0);
    CHECK(g8.get<uint64_t>(B + VT) == B + GEN);
    // transient (right after a game start): granted later, installed on the short retry
    k8.refuse = false;
    s8.step(805);
    CHECK(!s8.installed());  // not before the retry time
    s8.step(811);
    CHECK(s8.installed());
  }
  {  // bootstrap gap protection unreadable (protection() == -1, transient right after a game
     // start on PS5): BlockMapper::map() fails retryable, so the sink retries in 10 s, not 300 s
    FakeKernel k30;
    FakeGame g30(k30);
    setupGame(g30, k30);
    k30.prot.erase(GAP);  // protection(GAP) now returns -1
    BlockMapper mapper30(g30, k30);
    BlockSpec spec30;
    spec30.slot = B + VT;
    spec30.gaps = {GAP};
    spec30.blocks = {BLK};
    spec30.size = NativeSink::kBlockSize;
    spec30.gotMprotect = B + GOT_MPROT;
    spec30.gotError = B + GOT_ERR;
    CHECK(mapper30.map(spec30) == 0 && mapper30.retryable());
    CHECK(mapper30.why() && !std::strcmp(mapper30.why(), "bootstrap gap protection unreadable"));
    CHECK(g30.bootRuns == 0 && g30.get<uint64_t>(B + VT) == B + GEN);
    NativeSink s30(g30, k30, sigs());
    fakeTime(s30);
    PcmPipeline p30(48000, {48000, 2});
    CHECK(s30.prepare(p30));
    s30.step(3000);
    CHECK(!s30.installed() && g30.bootRuns == 0);
    k30.prot[GAP] = 3;  // granted later
    s30.step(3005);
    CHECK(!s30.installed());  // not before the 10 s retry
    s30.step(3011);
    CHECK(s30.installed());
    s30.uninstall();
  }
  {  // no station 0xFD094486 in the list: not installed, nothing touched
    FakeKernel k9;
    FakeGame g9(k9);
    g9.put<uint64_t>(B + VT, B + GEN);
    g9.put<uint64_t>(B + 0x200, B + GEN);
    NativeSink s9(g9, k9, sigs());
    fakeTime(s9);
    PcmPipeline p9(48000, {48000, 2});
    CHECK(s9.prepare(p9));
    s9.step(900);
    CHECK(!s9.installed());
    CHECK(g9.bootRuns == 0);
  }

  // Signature tables: live checks decide which one drives the game.
  const std::string good = "check.0x100=0x5000\ncheck.0x108=0x6000\ncheck.0x110=0x7000\ncheck.0x118=0x8000\n";
  const std::string wrong = "check.0x100=0x9000\ncheck.0x108=0x6000\ncheck.0x110=0xa000\ncheck.0x118=0xb000\n";
  auto fingerprint = [](FakeGame& g, bool hooked) {
    g.put<uint64_t>(B + 0x100, hooked ? 0x7777000ull : B + 0x5000);  // a mod hooked one slot
    g.put<uint64_t>(B + 0x108, B + 0x6000);
    g.put<uint64_t>(B + 0x110, B + 0x7000);
    g.put<uint64_t>(B + 0x118, B + 0x8000);
  };
  {  // parse: check lines are checks, not values; CRLF files work
    SigValues v;
    CHECK(v.parse("a=0x10\r\ncheck.0x100=0x5000\r\ncheck.bad=1\n"));
    uint64_t x = 0;
    CHECK(v.size() == 1 && v.checks() == 1 && v.get("a", x) && x == 0x10 && !v.get("check.0x100", x));
  }
  {  // the first matching table wins; a table for another version is skipped
    FakeKernel k21;
    FakeGame g21(k21);
    setupGame(g21, k21);
    fingerprint(g21, false);
    std::vector<NativeSink::SigTable> t;
    t.push_back({"wrong", sigs(wrong, false)});
    t.push_back({"unchecked", sigs("", false)});
    t.push_back({"good", sigs(good, false)});
    NativeSink s21(g21, k21, std::move(t), true);
    fakeTime(s21);
    PcmPipeline p21(48000, {48000, 2});
    CHECK(s21.prepare(p21));
    s21.step(2100);
    CHECK(s21.installed());
    CHECK(s21.sigsOrigin() == "good");
  }
  {  // 3 of 4 checks match (one slot hooked by a mod): still this version
    FakeKernel k22;
    FakeGame g22(k22);
    setupGame(g22, k22);
    fingerprint(g22, true);
    NativeSink s22(g22, k22, sigs(good, false));
    fakeTime(s22);
    PcmPipeline p22(48000, {48000, 2});
    CHECK(s22.prepare(p22));
    s22.step(2200);
    CHECK(s22.installed());
  }
  {  // only a table for another version: never installs, writes nothing
    FakeKernel k23;
    FakeGame g23(k23);
    setupGame(g23, k23);
    fingerprint(g23, false);
    NativeSink s23(g23, k23, sigs(wrong, false));
    fakeTime(s23);
    PcmPipeline p23(48000, {48000, 2});
    CHECK(!s23.prepare(p23));  // refused up front
    s23.step(2300);
    s23.step(2400);
    CHECK(!s23.installed());
    CHECK(s23.sigsOrigin().empty());
    CHECK(g23.writes == 0 && g23.bootRuns == 0);
    CHECK(g23.get<uint64_t>(B + VT) == B + GEN);
  }
  {  // the game isn't readable at start (payload before the game): decided once it is
    FakeKernel k25;
    FakeGame g25(k25);
    setupGame(g25, k25);
    fingerprint(g25, false);
    g25.pid_ = 0;
    NativeSink s25(g25, k25, sigs(good, false));
    fakeTime(s25);
    PcmPipeline p25(48000, {48000, 2});
    CHECK(s25.prepare(p25));
    CHECK(s25.sigsOrigin().empty());
    g25.pid_ = 100;
    s25.step(2500);
    CHECK(s25.installed());
    CHECK(s25.sigsOrigin() == "test");
  }
  {  // a legacy export is refused unless explicitly allowed
    FakeKernel k24;
    FakeGame g24(k24);
    setupGame(g24, k24);
    fingerprint(g24, false);
    std::vector<NativeSink::SigTable> t;
    t.push_back({"wrong", sigs(wrong, false)});
    t.push_back({"unchecked", sigs("", false)});
    PcmPipeline p24(48000, {48000, 2});
    {
      NativeSink refused(g24, k24, t);
      fakeTime(refused);
      CHECK(!refused.prepare(p24));
      CHECK(refused.sigsRefused() && refused.sigsOrigin().empty());
      CHECK(g24.writes == 0 && g24.bootRuns == 0);
    }
    NativeSink s24(g24, k24, std::move(t), true);
    fakeTime(s24);
    CHECK(s24.prepare(p24));
    s24.step(2400);
    CHECK(s24.installed());
    CHECK(s24.sigsOrigin() == "unchecked");
  }
  {  // setOnTick: fires about every 500 ms on the input thread (even without setOnInput),
     // with the sink running, and stops cleanly on stop() (no tick after teardown)
    FakeKernel k41;
    FakeGame g41(k41);
    setupGame(g41, k41);
    NativeSink s41(g41, k41, sigs());
    fakeTime(s41);
    PcmPipeline p41(48000, {48000, 2});
    CHECK(s41.prepare(p41));
    std::mutex m41;
    std::condition_variable cv41;
    std::vector<std::chrono::steady_clock::time_point> hits;
    s41.setOnTick([&] {
      std::lock_guard<std::mutex> l(m41);
      hits.push_back(std::chrono::steady_clock::now());
      cv41.notify_all();
    });
    CHECK(s41.start(p41));
    {
      std::unique_lock<std::mutex> l(m41);
      CHECK(cv41.wait_for(l, std::chrono::seconds(5), [&] { return hits.size() >= 2; }));
      const auto gapMs = std::chrono::duration_cast<std::chrono::milliseconds>(hits[1] - hits[0]).count();
      CHECK(gapMs >= 400 && gapMs <= 2000);
    }
    s41.stop();
    size_t n = 0;
    {
      std::lock_guard<std::mutex> l(m41);
      n = hits.size();
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(700));
    {
      std::lock_guard<std::mutex> l(m41);
      CHECK(hits.size() == n);  // nothing after stop()
    }
  }
  {  // TriggerGesture: closing the wheel drops an active gesture (the pollInput fix relies on
     // the close poll reaching feed() even when the pad read failed)
    TriggerGesture g;
    CHECK(g.feed(990, true, 0) == TriggerGesture::Event::None);  // wheel already open
    CHECK(g.feed(1000, true, TriggerGesture::kL2) == TriggerGesture::Event::None);
    CHECK(g.active());
    CHECK(g.feed(1010, false, 0) == TriggerGesture::Event::None);  // wheel closed while held
    CHECK(!g.active());
    CHECK(g.feed(1020, true, 0) == TriggerGesture::Event::None);  // release after reopening: no event
  }
  {  // the built-in table parses and carries enough live checks
    SigValues v;
    CHECK(v.parse(builtinSigsText()));
    uint64_t x = 0;
    CHECK(v.size() >= 60 && v.checks() >= 8 && v.get("wave_player_vtable", x) && x);
  }
  {  // sink logging through the SPSC queue and health noteSink integration
    FakeKernel k40;
    FakeGame g40(k40);
    setupGame(g40, k40);
    NativeSink s40(g40, k40, sigs());
    fakeTime(s40);
    PcmPipeline p40(48000, {48000, 2});
    CHECK(s40.prepare(p40));
    CHECK(ensureDir(kDataDir));
    const std::string hpath = std::string(kDataDir) + "/native_sink_health_test.txt";
    std::remove(hpath.c_str());
    CHECK(startHealthSnapshotWriter(hpath, std::chrono::milliseconds(20)));
    resetSinkLogForTest();
    bindSinkLogProducerThread();
    const double t40 = 100;
    s40.step(t40);
    CHECK(s40.installed());
    s40.step(t40 + 5.1);  // the 5 s telemetry tick publishes noteSink
    unbindSinkLogProducerThread();
    CHECK(sinkLogDroppedCount() == 0);
    CHECK(flushSinkLogs(64) > 0);
    bool healthOk = false;
    char blockLine[64];
    std::snprintf(blockLine, sizeof blockLine, "block=0x%llx ticks_5s=", static_cast<unsigned long long>(BLK));
    for (int i = 0; i < 200 && !healthOk; ++i) {
      std::string text;
      if (readFile(hpath, text) &&
          text.find("sink=native station=fd094486/52 mixer=installed\n") != std::string::npos &&
          text.find(blockLine) != std::string::npos) {
        healthOk = true;
      } else {
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
      }
    }
    CHECK(healthOk);
    stopHealthSnapshotWriter();
    std::remove(hpath.c_str());
    resetSinkLogForTest();
  }

  if (g_fail) return std::fprintf(stderr, "%d check(s) failed\n", g_fail), 1;
  std::puts("native_sink: all checks passed");
  return 0;
}
