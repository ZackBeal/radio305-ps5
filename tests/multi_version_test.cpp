// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 ZackBeal
// Multi-built-in signature tables, runtime safety gates and host tests for Phase 2.
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <map>
#include <string>
#include <utility>
#include <vector>

#include "audio/pcm_pipeline.hpp"
#include "game/block_mapper.hpp"
#include "game/boot/boot_bin.h"
#include "game/evict_hook.hpp"
#include "game/game_kernel.hpp"
#include "game/game_memory.hpp"
#include "game/mixer/mixer_bin.h"
#include "game/no_track.hpp"
#include "game/notrack/notrack_bin.h"
#include "game/settings/settings_abi.h"
#include "game/sig_values.hpp"
#include "game/station_takeover.hpp"
#include "platform/platform.hpp"
#include "sink/native_sink.hpp"

using namespace sr;

static int g_fail = 0;
#define CHECK(c) \
  do { if (!(c)) { std::fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); ++g_fail; } } while (0)

constexpr uint64_t B = GameMemory::kUsualImageBase;
constexpr uint64_t VT = 0xA395598, GEN = 0x6049F0, MGR = 0xDCEC6C0, BSS_END = 0xE7C54E8;
constexpr uint64_t GOT_MPROT = 0xA3EA9A8, GOT_ERR = 0xA3EA5F0;
constexpr uint64_t ALT_MPROT = 0xA3EA9B0, ALT_ERR = 0xA3EA600;
constexpr uint64_t VT_01547 = 0xA2F1688, GEN_01547 = 0x5CC5E0, MGR_01547 = 0xDC08A10, BSS_END_01547 = 0xE6E1DA8;
constexpr uint64_t ENGINE_01547 = 0xE6D7F80;
constexpr uint64_t GOT_MPROT_01547 = 0xA346AA0, GOT_ERR_01547 = 0xA3466E0;
constexpr uint64_t MMAP = 0x800012970, MPROT = 0x800015000, ERR = 0x800002d80;
constexpr uint64_t ENGINE = 0xE7BB860, TICK = 0x1548;
const uint64_t BLK = B + NativeSink::blockFor(BSS_END);
constexpr uint64_t kOccupiedGap = 0x5A5A5A5A5A5A5A5Aull;

class FakeKernel final : public GameKernel {
 public:
  int protection(uint64_t va, size_t) override {
    auto it = prot.find(va);
    return it == prot.end() ? -1 : it->second;
  }
  bool setProtection(uint64_t va, size_t, int p) override {
    auto it = prot.find(va);
    if (it == prot.end()) return false;
    it->second = p;
    return true;
  }
  uint64_t libkernelSymbol(const char* nid) override {
    if (!std::strcmp(nid, "BPE9s9vQQXo")) return MMAP;
    if (!std::strcmp(nid, "vSMAm3cxYTY")) return MPROT;
    if (!std::strcmp(nid, "9BcDykPmo1I")) return ERR;
    return 0;
  }
  std::map<uint64_t, int> prot;
};

class FakeGame final : public GameMemory {
 public:
  explicit FakeGame(FakeKernel& k) : k_(k) {}
  bool attach() override {
    if (pid_ <= 0 && attachPid > 0) pid_ = attachPid;
    return pid_ > 0;
  }
  bool attached() const override { return pid_ > 0; }
  int pid() const override { return pid_; }
  uint64_t imageBase() const override { return pid_ > 0 ? base : 0; }
  std::string titleId() const override { return pid_ > 0 ? titleId_ : std::string(); }
  Identity identity() const override {
    return {pid_, pid_ > 0 ? base : 0, pid_ > 0 ? titleId_ : std::string()};
  }
  // The code probe (station_current_track, the settings entries) finds real bytes in every test
  // image; native_sink_test covers a console that refuses.
  bool probeCode(uint64_t, void* dst, size_t n) override { return std::memset(dst, 0x90, n), true; }
  bool read(uint64_t va, void* dst, size_t n) override {
    auto* d = static_cast<uint8_t*>(dst);
    for (size_t i = 0; i < n; ++i) {
      auto it = mem_.find(va + i);
      d[i] = it == mem_.end() ? 0 : it->second;
    }
    return pid_ > 0;
  }
  bool write(uint64_t va, const void* src, size_t n) override {
    if (pid_ <= 0) return false;
    const auto* s = static_cast<const uint8_t*>(src);
    writeLog_.push_back({va, n});
    for (size_t i = 0; i < n; ++i) mem_[va + i] = s[i];
    ++writes;
    uint64_t v = 0;
    if (va == base + waveVtable && n == 8 && (std::memcpy(&v, src, 8), isGap(v))) {
      bootGap = v;
      ++bootRuns;
      if (audioRuns) runBootstrap();
    }
    return true;
  }
  void runBootstrap() {
    const uint64_t G = bootGap;
    const uint64_t fn = get<uint64_t>(G + kBootMmap), blk = get<uint64_t>(G + kBootBlk);
    if (get<uint32_t>(G + kBootFlag) != 0 || fn != MMAP) return;
    if (k_.prot.count(blk)) {  // MAP_EXCL: something is there already
      put<uint64_t>(G + kBootResult, ~0ull);
      put<uint32_t>(G + kBootErr, 12);
    } else {
      k_.prot[blk] = 3;
      put<uint64_t>(G + kBootResult, blk);
    }
    put<uint32_t>(G + kBootFlag, 2);
  }
  template <class T>
  void put(uint64_t va, T v) {
    const auto* p = reinterpret_cast<const uint8_t*>(&v);
    for (size_t i = 0; i < sizeof v; ++i) mem_[va + i] = p[i];
  }
  template <class T>
  T get(uint64_t va) {
    T v{};
    read(va, &v, sizeof v);
    return v;
  }
  struct Write {
    uint64_t addr;
    size_t size;
  };
  bool wroteIn(uint64_t lo, uint64_t hi) const {
    for (const auto& w : writeLog_)
      if (w.addr < hi && w.addr + w.size > lo) return true;
    return false;
  }
  bool isGap(uint64_t v) const {
    for (int i = 0; i < NativeSink::kGapChoices; ++i)
      if (v == base + NativeSink::gapFor(bssEnd, i)) return true;
    const NativeSink::AuditedBuild* ab = NativeSink::auditedBuildForBss(bssEnd);
    if (ab)
      for (int i = 0; i < NativeSink::kSafeBssGapChoices; ++i)
        if (ab->safeBssGaps[i] && v == base + ab->safeBssGaps[i]) return true;
    return false;
  }
  FakeKernel& k_;
  int pid_ = 100;
  int attachPid = 0;
  uint64_t base = B;
  uint64_t bssEnd = BSS_END;
  uint64_t waveVtable = VT, waveGenerate = GEN;
  std::string titleId_ = "PPSA38500";
  int writes = 0, bootRuns = 0;
  bool audioRuns = true;
  uint64_t bootGap = 0;
  std::vector<Write> writeLog_;
  std::map<uint64_t, uint8_t> mem_;
};

static void setupGame(FakeGame& g, FakeKernel& k) {
  const uint64_t b = g.base;
  for (int i = 0; i < NativeSink::kGapChoices; ++i) {
    const uint64_t gap = NativeSink::gapFor(BSS_END, i);
    if (gap) k.prot[b + gap] = 3;
  }
  g.put<uint64_t>(b + VT, b + GEN);
  g.put<uint64_t>(b + GOT_MPROT, MPROT);
  g.put<uint64_t>(b + GOT_ERR, ERR);
  g.put<uint64_t>(b + ALT_MPROT, MPROT);
  g.put<uint64_t>(b + ALT_ERR, ERR);
  const uint64_t eng = 0x1100000000ull;
  g.put<uint64_t>(b + ENGINE, eng);
  g.put<uint32_t>(eng + TICK, 1);
  const uint64_t mgr = 0x1000000000ull, st0 = mgr + 0x2000, st1 = mgr + 0x3000,
                 a0 = mgr + 0x4000, a1 = mgr + 0x5000;
  g.put<uint64_t>(b + MGR, mgr);
  g.put<uint32_t>(mgr + 0x840, 2);
  g.put<uint64_t>(mgr + 0x40, st0);
  g.put<uint64_t>(mgr + 0x48, st1);
  g.put<uint64_t>(st0 + 0x368, a0);
  g.put<uint32_t>(a0 + 8, 0x12345678);
  g.put<uint16_t>(st0 + 8, 13);
  g.put<uint64_t>(st1 + 0x368, a1);
  g.put<uint32_t>(a1 + 8, 0xFD094486u);
  g.put<uint16_t>(st1 + 8, 52);
  for (int i = 0; i < 4; ++i) {
    g.put<uint64_t>(b + 0xa350fa0 + uint64_t(i) * 8, b + 0x1715b40 + uint64_t(i) * 8);
    g.put<uint64_t>(b + 0xa350d40 + uint64_t(i) * 8, b + 0x4514e80 + uint64_t(i) * 8);
  }
  g.put<uint64_t>(b + 0xa350fa0 + 0x20, b + 0x1715b40);
  g.put<uint64_t>(b + 0xa350d40 + 0x20, b + 0x4514e80);
  for (int i = 0; i < 8; ++i) g.put<uint64_t>(b + 0x100 + uint64_t(i) * 8, b + 0x1000 + uint64_t(i) * 0x100);
  for (int i = 0; i < 8; ++i) g.put<uint8_t>(b + 0x1b482b0 + uint64_t(i), NoTrackHook::kOriginal[i]);
}

// PPSA01547 01.003.001 radio manager and audio engine state for NativeSink::step()'s install.
static void setupRadio01547(FakeGame& g) {
  const uint64_t b = g.base;
  const uint64_t eng = 0x1100000000ull;
  g.put<uint64_t>(b + ENGINE_01547, eng);
  g.put<uint32_t>(eng + TICK, 1);
  const uint64_t mgr = 0x1000000000ull, st0 = mgr + 0x2000, st1 = mgr + 0x3000,
                 a0 = mgr + 0x4000, a1 = mgr + 0x5000;
  g.put<uint64_t>(b + MGR_01547, mgr);
  g.put<uint32_t>(mgr + 0x840, 2);
  g.put<uint64_t>(mgr + 0x40, st0);
  g.put<uint64_t>(mgr + 0x48, st1);
  g.put<uint64_t>(st0 + 0x368, a0);
  g.put<uint32_t>(a0 + 8, 0x12345678);
  g.put<uint16_t>(st0 + 8, 13);
  g.put<uint64_t>(st1 + 0x368, a1);
  g.put<uint32_t>(a1 + 8, 0xFD094486u);
  g.put<uint16_t>(st1 + 8, 52);
}

static std::string baseKeys(uint64_t mprotRva = GOT_MPROT, uint64_t errRva = GOT_ERR, bool withAudioEngine = true) {
  std::string s =
      "wave_player_vtable=0xa395598\nwave_player_generate=0x6049f0\nwave_player.sound_id=0x34\n"
      "wave_player.channels=0x78\nwave_player.buffers=0x8\n"
      "mixer=0xdd42b98\nmixer.pool=0x28\n";
  if (withAudioEngine) s += "audio_engine=0xe7bb860\n";
  s += "audio_engine.tick=0x1548\n"
       "radio_mgr=0xdcec6c0\nradio_mgr.count=0x840\nradio_mgr.list=0x40\n"
       "station.asset=0x368\nimage.bss_end=0xe7c54e8\n";
  char line[128];
  std::snprintf(line, sizeof line, "import.sceKernelMprotect=0x%llx\nimport.__error=0x%llx\n",
                (unsigned long long)mprotRva, (unsigned long long)errRva);
  return s + line;
}

static std::vector<NativeSink::SigTable> builtinSigTableList() {
  std::vector<NativeSink::SigTable> tabs;
  for (const auto& t : builtinSigTables()) {
    SigValues v;
    CHECK(v.parse(t.text ? t.text : ""));
    tabs.push_back({t.name ? t.name : "", std::move(v), t.titleId ? t.titleId : "", true, t.audited});
  }
  return tabs;
}

static const char kChecks[] =
    "check.0x100=0x1000\ncheck.0x108=0x1100\ncheck.0x110=0x1200\ncheck.0x118=0x1300\n"
    "check.0x120=0x1400\ncheck.0x128=0x1500\ncheck.0x130=0x1600\ncheck.0x138=0x1700\n";

static const char kTakeoverSigs[] =
    "radio_mgr.wheel=0x964\nradio_mgr.callbacks=0xd78\nstation_current_track=0x1b482b0\n"
    "text_store.count=0xa0000\ntext_store.bitmap=0xa0008\ntext_store.pool=0xa0010\n"
    "text_store.stride=0xa0018\npad0=0xadb0000\npad.held=0x30\ncallback_vtable=0xa2ee5a8\n"
    "radio_mgr.list_dirty=0x978\nstation.reception=0x64c\n"
    "emitter.veh_vtable=0xa350fa0\nemitter.veh_evict=0x1715b40\n"
    "emitter.port_vtable=0xa350d40\nemitter.port_evict=0x4514e80\nemitter.evict_slot=0x20\n"
    "radio_mgr.tuned=0xf68\ntext_object_vtable=0xa3b7d20\n"
    "check.0xa350fa0=0x1715b40\ncheck.0xa350fa8=0x1715b48\ncheck.0xa350fb0=0x1715b50\ncheck.0xa350fb8=0x1715b58\n"
    "check.0xa350d40=0x4514e80\ncheck.0xa350d48=0x4514e88\ncheck.0xa350d50=0x4514e90\ncheck.0xa350d58=0x4514e98\n";

static void settingsArena(FakeGame& g, std::string& extra) {
  const uint64_t arena = BLK + 0x50000;
  const uint8_t textHead[9] = {0x55, 0x48, 0x89, 0xE5, 0x41, 0x57, 0x41, 0x5F, 0x5D};
  for (size_t i = 0; i < sizeof textHead; ++i) g.put<uint8_t>(arena + i, textHead[i]);
  g.put<uint8_t>(arena + 9, 0xE9);
  g.put<int32_t>(arena + 10, int32_t(int64_t(arena + 0x100) - int64_t(arena + 9 + 5)));
  const uint8_t sub8[4] = {0x48, 0x83, 0xEC, 0x08};
  for (size_t i = 0; i < sizeof sub8; ++i) g.put<uint8_t>(arena + 0x2FC + i, sub8[i]);
  g.put<uint8_t>(arena + 0x300, 0xE8);
  g.put<int32_t>(arena + 0x301, int32_t(int64_t(arena + 0x220) - int64_t(arena + 0x300 + 5)));
  for (int i = 5; i < 8; ++i) g.put<uint8_t>(arena + 0x300 + uint64_t(i), 0x90);
  const uint8_t add8ret[5] = {0x48, 0x83, 0xC4, 0x08, 0xC3};
  for (size_t i = 0; i < sizeof add8ret; ++i) g.put<uint8_t>(arena + 0x308 + i, add8ret[i]);
  g.put<uint64_t>(arena + 0xB000, arena + 0xB008);
  g.put<uint64_t>(arena + 0xB008, arena + 0xC000);
  g.put<uint32_t>(arena + 0xB008 + 8, 0x90);
  g.put<uint32_t>(arena + 0xB008 + 0xC, 128);
  g.put<uint32_t>(arena + 0xB008 + 0x10, 21);
  const char* attrNames[13] = {"category", "section", "title", "desc", "sort", "widget", "umin",
                               "umax", "ustep", "smin", "smax", "sstep", "nosave"};
  for (int i = 0; i < 13; ++i) g.put<uint32_t>(arena + 0xB100 + uint64_t(i) * 4, 0xA0000001u + uint32_t(i) * 0x1111u);
  for (int i = 0; i < 8; ++i)
    g.put<uint64_t>(B + 0xa3b7d20 + uint64_t(i) * 8, arena + 0xB200 + uint64_t(i) * 8);
  auto addSig = [&extra](const char* name, uint64_t va) {
    char line[128];
    std::snprintf(line, sizeof line, "settings.%s=0x%llx\n", name, (unsigned long long)(va - B));
    extra += line;
  };
  addSig("text_lookup", arena);
  addSig("tab_populate", arena + 0x300);
  addSig("tab_enum_fn", arena + 0x220);
  addSig("add_row", arena + 0x400);
  addSig("row_pool", arena + 0xB000);
  addSig("commit_ret", arena + 0xB400);
  addSig("row_vtable", arena + 0xB300);
  extra += "settings.tab_hash_off=0x22c\n";
  for (int i = 0; i < 13; ++i) {
    char name[64];
    std::snprintf(name, sizeof name, "attr_%s", attrNames[i]);
    addSig(name, arena + 0xB100 + uint64_t(i) * 4);
  }
}

static double g_clock = 0;
static void fakeTime(NativeSink& s) {
  s.mapper().setTime([] { return g_clock; }, [](double d) { g_clock += d; });
}

static SigValues::Verdict::Kind verifyCase(int total, int matching) {
  FakeKernel k;
  FakeGame g(k);
  for (int i = 0; i < total; ++i) {
    const uint64_t want = uint64_t(i < matching ? 0x2000 + i * 0x100 : 0x9000 + i * 0x100);
    g.put<uint64_t>(g.base + 0x200 + uint64_t(i) * 8, g.base + want);
  }
  std::string text = "a=0x1\n";
  for (int i = 0; i < total; ++i) {
    char line[96];
    std::snprintf(line, sizeof line, "check.0x%llx=0x%llx\n", (unsigned long long)(0x200 + i * 8),
                  (unsigned long long)(0x2000 + i * 0x100));
    text += line;
  }
  SigValues v;
  CHECK(v.parse(text));
  return v.verify(g, g.base).kind;
}

int main() {
  // (a) metadata lines: arbitrary strings, separate from values/checks
  {
    SigValues v;
    CHECK(v.parse("a=0x10\nmeta.title_id=PPSA01547\nmeta.complete=1\nmeta.notrack_dual=1\ncheck.0x100=0x5000\n"));
    uint64_t x = 0;
    CHECK(v.size() == 1 && v.checks() == 1);
    CHECK(v.get("a", x) && x == 0x10);
    CHECK(!v.get("meta.title_id", x));
    CHECK(v.meta("title_id") == "PPSA01547");
    CHECK(v.meta("complete") == "1");
    CHECK(v.meta("notrack_dual") == "1");
    CHECK(v.meta("absent").empty());
    SigValues n;
    CHECK(n.parse("meta.custom=arbitrary-Text\nb=2\n"));
    CHECK(n.size() == 1 && n.meta("custom") == "arbitrary-Text");
    SigValues onlyMeta;
    CHECK(onlyMeta.parse("meta.title_id=PPSA01547\n"));
    CHECK(onlyMeta.size() == 0 && onlyMeta.checks() == 0 && onlyMeta.meta("title_id") == "PPSA01547");
  }

  // (b) M1: minimum check count 8 (7 matching -> Mismatch; 8 -> Match; 6/8 -> Match; 5/8 -> Mismatch)
  {
    CHECK(verifyCase(7, 7) == SigValues::Verdict::Kind::Mismatch);
    CHECK(verifyCase(8, 8) == SigValues::Verdict::Kind::Match);
    CHECK(verifyCase(8, 6) == SigValues::Verdict::Kind::Match);
    CHECK(verifyCase(8, 5) == SigValues::Verdict::Kind::Mismatch);
  }

  // (c1) second built-in selected when the first mismatches
  {
    FakeKernel k;
    FakeGame g(k);
    setupGame(g, k);
    FakeKernel k2;
    FakeGame g2(k2);
    setupGame(g2, k2);
    std::string miss = baseKeys() + "check.0x100=0x8000\ncheck.0x108=0x8100\ncheck.0x110=0x8200\ncheck.0x118=0x8300\n"
                       "check.0x120=0x8400\ncheck.0x128=0x8500\ncheck.0x130=0x8600\ncheck.0x138=0x8700\n";
    std::vector<NativeSink::SigTable> tabs;
    SigValues s1, s2;
    CHECK(s1.parse(miss) && s2.parse(baseKeys() + kChecks));
    tabs.push_back({"built-in bad", std::move(s1), "PPSA38500", true, true});
    tabs.push_back({"built-in good", std::move(s2), "PPSA38500", true, true});
    NativeSink s(g, k, std::move(tabs));
    fakeTime(s);
    PcmPipeline p(48000, {48000, 2});
    CHECK(s.prepare(p));
    CHECK(s.sigsOrigin() == "built-in good");
    CHECK(s.sigsAudited());
  }

  // (c2) M6: cross-title built-in skipped even when its checks match
  {
    FakeKernel k;
    FakeGame g(k);
    setupGame(g, k);
    g.titleId_ = "PPSA01547";
    std::vector<NativeSink::SigTable> tabs;
    SigValues s1, s2;
    CHECK(s1.parse(baseKeys() + kChecks) && s2.parse(baseKeys() + kChecks));
    tabs.push_back({"built-in wrong title", std::move(s1), "PPSA38500", true, true});
    tabs.push_back({"built-in right title", std::move(s2), "PPSA01547", true, true});
    NativeSink s(g, k, std::move(tabs));
    fakeTime(s);
    PcmPipeline p(48000, {48000, 2});
    CHECK(s.prepare(p));
    CHECK(s.sigsOrigin() == "built-in right title");
  }

  // (c3) M2: partial external table missing audio_engine falls through to the valid built-in
  {
    FakeKernel k;
    FakeGame g(k);
    setupGame(g, k);
    std::vector<NativeSink::SigTable> tabs;
    SigValues partial, good;
    CHECK(partial.parse(baseKeys(GOT_MPROT, GOT_ERR, false) + kChecks));
    CHECK(good.parse(baseKeys() + kChecks));
    tabs.push_back({"external partial", std::move(partial), "", false, false});
    tabs.push_back({"built-in good", std::move(good), "PPSA38500", true, true});
    NativeSink s(g, k, std::move(tabs));
    fakeTime(s);
    PcmPipeline p(48000, {48000, 2});
    CHECK(s.prepare(p));
    CHECK(s.sigsOrigin() == "built-in good");
  }

  // (d) M5: unchecked table title_id enforcement, built-in without checks never accepted
  {
    auto runUnchecked = [](const std::string& meta, bool builtin, bool expectAccepted) {
      FakeKernel k;
      FakeGame g(k);
      setupGame(g, k);
      g.titleId_ = "PPSA01547";
      std::string text = baseKeys() + meta;
      SigValues v;
      CHECK(v.parse(text));
      std::vector<NativeSink::SigTable> tabs;
      tabs.push_back({"unchecked", std::move(v), "", builtin, false});
      NativeSink s(g, k, std::move(tabs), true);
      fakeTime(s);
      PcmPipeline p(48000, {48000, 2});
      const bool ok = s.prepare(p);
      CHECK(ok == expectAccepted);
      if (expectAccepted)
        CHECK(s.sigsOrigin() == "unchecked");
      else
        CHECK(s.sigsRefused() && s.sigsOrigin().empty());
    };
    runUnchecked("", false, false);                                    // missing title_id
    runUnchecked("meta.title_id=PPSA38500\n", false, false);           // wrong title_id
    runUnchecked("meta.title_id=PPSA01547\n", false, true);            // matching title_id
    runUnchecked("meta.title_id=PPSA01547\n", true, false);            // built-in without checks
  }

  // (e1) B2: wave_player.sound_id != 0x34 (or missing) is refused
  {
    {
      FakeKernel k;
      FakeGame g(k);
      setupGame(g, k);
      std::string text = baseKeys() + kChecks;
      const size_t at = text.find("wave_player.sound_id=0x34");
      CHECK(at != std::string::npos);
      text.replace(at, std::strlen("wave_player.sound_id=0x34"), "wave_player.sound_id=0x35");
      SigValues v;
      CHECK(v.parse(text));
      NativeSink s(g, k, std::move(v));
      fakeTime(s);
      PcmPipeline p(48000, {48000, 2});
      CHECK(!s.prepare(p));
      CHECK(g.writes == 0);
    }
    {
      FakeKernel k;
      FakeGame g(k);
      setupGame(g, k);
      std::string text = baseKeys() + kChecks;
      const size_t at = text.find("wave_player.sound_id=0x34\n");
      CHECK(at != std::string::npos);
      text.erase(at, std::strlen("wave_player.sound_id=0x34\n"));
      SigValues v;
      CHECK(v.parse(text));
      NativeSink s(g, k, std::move(v));
      fakeTime(s);
      PcmPipeline p(48000, {48000, 2});
      CHECK(!s.prepare(p));
      CHECK(g.writes == 0);
    }
    // B2: channel count (+0x78) and buffer id array (+0x8) must match the mixer.c ABI.
    auto checkFieldRefused = [](const char* from, const char* to) {
      FakeKernel k;
      FakeGame g(k);
      setupGame(g, k);
      std::string text = baseKeys() + kChecks;
      const size_t at = text.find(from);
      CHECK(at != std::string::npos);
      if (at == std::string::npos) return;
      text.replace(at, std::strlen(from), to);
      SigValues v;
      CHECK(v.parse(text));
      NativeSink s(g, k, std::move(v));
      fakeTime(s);
      PcmPipeline p(48000, {48000, 2});
      CHECK(!s.prepare(p));
      CHECK(g.writes == 0);
    };
    checkFieldRefused("wave_player.channels=0x78", "wave_player.channels=0x79");
    checkFieldRefused("wave_player.buffers=0x8", "wave_player.buffers=0x10");
  }

  // (e2) Q4: bad icon_index spacing disables only the wheel icon
  {
    auto checkIcon = [](bool badSpacing, bool expectIconOk) {
      FakeKernel k;
      FakeGame g(k);
      setupGame(g, k);
      g.put<uint32_t>(0x1000000000ull + 0x964, 2);  // station already on the wheel
      std::string extra = kTakeoverSigs;
      extra += "radio_mgr.ui=0x8\nradio_mgr.ui_count=0x10\nicon_index.pages=0xe376c00\n"
               "icon_index.counts=0xe377c00\nicon_index.buckets=";
      extra += badSpacing ? "0xe399c00\n" : "0xe379c10\n";
      extra += "icon_slots=0xe76f230\nicon_texture_vtable=0xa398c50\n";
      SigValues v;
      CHECK(v.parse(baseKeys() + kChecks + extra));
      NativeSink s(g, k, std::move(v));
      fakeTime(s);
      s.setTakeover(true);
      PcmPipeline p(48000, {48000, 2});
      CHECK(s.prepare(p));
      CHECK(s.iconSigsOk() == expectIconOk);
      s.step(100);
      CHECK(s.installed());  // audio/takeover still install
    };
    checkIcon(false, true);
    checkIcon(true, false);
  }

  // (e3) M7: settings menu forced off on an unaudited table; installed on an audited one
  {
    auto runSettings = [](bool audited, bool expectInstalled) {
      FakeKernel k;
      FakeGame g(k);
      setupGame(g, k);
      const uint64_t mgr = 0x1000000000ull;
      g.put<uint32_t>(mgr + 0x964, 2);
      std::string extra = kTakeoverSigs;
      settingsArena(g, extra);
      std::string keys = audited ? baseKeys() : baseKeys(ALT_MPROT, ALT_ERR);
      SigValues v;
      CHECK(v.parse(keys + kChecks + extra));
      NativeSink s(g, k, std::move(v));
      fakeTime(s);
      s.setTakeover(true);
      s.setSettingsConfig(SettingsMenuOptions{}, SettingsValues{}, nullptr, nullptr);
      PcmPipeline p(48000, {48000, 2});
      CHECK(s.prepare(p));
      CHECK(s.settingsSigsOk() == expectInstalled);
      s.step(200);
      s.step(202.1);
      const uint64_t dataVa = BLK + SR_OFF_SETTINGS_DATA;
      CHECK((g.get<uint32_t>(dataVa + offsetof(SettingsShared, enabled)) == 1) == expectInstalled);
      CHECK(g.wroteIn(BLK + 0x28000, BLK + 0x30000) == expectInstalled);
    };
    runSettings(true, true);
    runSettings(false, false);
  }

  // (e4) M3: NoTrackHook gated on meta.notrack_dual=1 for an unaudited table
  {
    auto runNotrack = [](bool unaudited, bool dual, bool expectHookOnReal) {
      FakeKernel k;
      FakeGame g(k);
      setupGame(g, k);
      const uint64_t mgr = 0x1000000000ull;
      g.put<uint32_t>(mgr + 0x964, 1);  // our station starts off the wheel: the unlock runs
      std::string keys = unaudited ? baseKeys(ALT_MPROT, ALT_ERR) : baseKeys();
      std::string extra = kTakeoverSigs;
      if (dual) extra += "meta.notrack_dual=1\n";
      SigValues v;
      CHECK(v.parse(keys + kChecks + extra));
      NativeSink s(g, k, std::move(v));
      fakeTime(s);
      s.setTakeover(true);
      PcmPipeline p(48000, {48000, 2});
      CHECK(s.prepare(p));
      CHECK(s.noTrackEnabled() == expectHookOnReal);
      s.step(300);  // installs the mixer
      s.step(301);  // unlock runs without the NoTrackHook gate blocking the takeover
      CHECK(s.installed());
      CHECK(g.get<uint32_t>(0x1000003000ull + 0x64c) == 0x3f800000u);  // reception = 1.0f
      CHECK(g.get<uint8_t>(mgr + 0x978) == 1);                         // list-dirty flag
      g.put<uint32_t>(mgr + 0x964, 2);  // the game sorts the station onto the wheel
      s.step(303);
      NoTrackHook hook(g, g.base + 0x1b482b0, BLK + StationTakeover::kOffStub);
      if (expectHookOnReal) {
        CHECK(hook.entry() == NoTrackHook::Entry::Ours);
      } else {
        CHECK(hook.entry() == NoTrackHook::Entry::Original);
        // real entry untouched and no scratch slot: the stub was never written either
        CHECK(!g.wroteIn(BLK + StationTakeover::kOffStub,
                         BLK + StationTakeover::kOffStub + NoTrackHook::kStubSize));
        // the takeover itself still advanced (evict hook armed on the station)
        const uint64_t evictState = BLK + EvictHook::kOffState;
        CHECK(g.get<uint64_t>(evictState) == EvictHook::kMagic);
      }
    };
    runNotrack(true, false, false);   // unaudited, no dual marker: NoTrackHook skipped
    runNotrack(true, true, true);     // unaudited, dual marker present: NoTrackHook enabled
    runNotrack(false, false, true);   // audited table: NoTrackHook enabled
  }

  // (e6) NoTrackHook disabled on a reused block whose real entry still holds a leftover jump of
  // ours (Ours): the takeover restores the original prologue bytes and never writes the stub (no
  // scratch resume pointer).
  {
    FakeKernel k;
    FakeGame g(k);
    setupGame(g, k);
    const uint64_t mgr = 0x1000000000ull;
    g.put<uint32_t>(mgr + 0x964, 2);  // station already on the wheel
    k.prot[BLK] = 7;                  // our block from an earlier run in this game process
    for (size_t i = 0; i < sizeof NativeSink::kTag; ++i)
      g.put<uint8_t>(BLK + NativeSink::kOffTag + i, uint8_t(NativeSink::kTag[i]));
    g.put<uint64_t>(BLK + NativeSink::kOffTag + 8, BLK);
    NoTrackHook leftover(g, g.base + 0x1b482b0, BLK + StationTakeover::kOffStub);
    CHECK(leftover.install({0xFD094486u}));
    CHECK(leftover.entry() == NoTrackHook::Entry::Ours);
    const uint64_t resume = g.get<uint64_t>(BLK + StationTakeover::kOffStub + kNoTrackResume);
    CHECK(resume == g.base + 0x1b482b0 + 7);
    const size_t writesBefore = g.writeLog_.size();
    SigValues v;
    CHECK(v.parse(baseKeys(ALT_MPROT, ALT_ERR) + kChecks + kTakeoverSigs));
    NativeSink s(g, k, std::move(v));
    fakeTime(s);
    s.setTakeover(true);
    PcmPipeline p(48000, {48000, 2});
    CHECK(s.prepare(p));
    CHECK(!s.noTrackEnabled());
    s.step(500);  // reused block install
    CHECK(s.installed());
    s.step(501);  // takeover removes the leftover jump
    CHECK(s.takeoverStatus() != StationTakeover::Status::SteppedAside);
    CHECK(leftover.entry() == NoTrackHook::Entry::Original);
    for (int i = 0; i < 8; ++i)
      CHECK(g.get<uint8_t>(g.base + 0x1b482b0 + uint64_t(i)) == NoTrackHook::kOriginal[i]);
    // the stub still holds the earlier run's real resume pointer and was not written at all
    CHECK(g.get<uint64_t>(BLK + StationTakeover::kOffStub + kNoTrackResume) == resume);
    bool stubWrote = false;
    for (size_t i = writesBefore; i < g.writeLog_.size(); ++i) {
      const auto& w = g.writeLog_[i];
      if (w.addr < BLK + StationTakeover::kOffStub + NoTrackHook::kStubSize &&
          w.addr + w.size > BLK + StationTakeover::kOffStub)
        stubWrote = true;
    }
    CHECK(!stubWrote);
    s.uninstall();
  }

  // (e7) NoTrackHook disabled and a foreign mod patches station_current_track: the takeover
  // detects Foreign and steps aside without writing anything.
  {
    FakeKernel k;
    FakeGame g(k);
    setupGame(g, k);
    const uint64_t mgr = 0x1000000000ull;
    g.put<uint32_t>(mgr + 0x964, 1);  // our station starts off the wheel: the unlock would run
    const uint8_t foreign[8] = {0xE9, 0x11, 0x22, 0x33, 0x44, 0x90, 0x90, 0x90};
    for (int i = 0; i < 8; ++i) g.put<uint8_t>(g.base + 0x1b482b0 + uint64_t(i), foreign[i]);
    SigValues v;
    CHECK(v.parse(baseKeys(ALT_MPROT, ALT_ERR) + kChecks + kTakeoverSigs));
    NativeSink s(g, k, std::move(v));
    fakeTime(s);
    s.setTakeover(true);
    PcmPipeline p(48000, {48000, 2});
    CHECK(s.prepare(p));
    CHECK(!s.noTrackEnabled());
    s.step(600);  // installs the mixer
    s.step(601);  // takeover sees Foreign and steps aside
    CHECK(s.takeoverStatus() == StationTakeover::Status::SteppedAside);
    for (int i = 0; i < 8; ++i)
      CHECK(g.get<uint8_t>(g.base + 0x1b482b0 + uint64_t(i)) == foreign[i]);
    CHECK(g.get<uint32_t>(0x1000003000ull + 0x64c) == 0);  // reception not written
    CHECK(g.get<uint8_t>(mgr + 0x978) == 0);                // list-dirty flag not written
    CHECK(!g.wroteIn(BLK + StationTakeover::kOffStub,
                     BLK + StationTakeover::kOffStub + NoTrackHook::kStubSize));
    s.uninstall();
  }

  // (e5) M8: an identity change on titleId resets the resolved session and re-chooses
  {
    FakeKernel k;
    FakeGame g(k);
    setupGame(g, k);
    g.titleId_ = "PPSA38500";
    SigValues a, b;
    CHECK(a.parse(baseKeys() + kChecks));
    CHECK(b.parse(baseKeys() + kChecks));
    std::vector<NativeSink::SigTable> tabs;
    tabs.push_back({"built-in A", std::move(a), "PPSA38500", true, true});
    tabs.push_back({"built-in B", std::move(b), "PPSA01547", true, true});
    NativeSink s(g, k, std::move(tabs));
    fakeTime(s);
    PcmPipeline p(48000, {48000, 2});
    CHECK(s.prepare(p));
    s.step(400);
    CHECK(s.installed() && s.sigsOrigin() == "built-in A");
    g.titleId_ = "PPSA01547";
    s.step(401);
    CHECK(s.installed());
    CHECK(s.sigsOrigin() == "built-in B");
    s.uninstall();
    CHECK(g.get<uint64_t>(g.base + VT) == g.base + GEN);
  }

  // (f) compiled-in signature tables: all game versions, metadata, order and check counts
  {
    const auto& tables = builtinSigTables();
    CHECK(tables.size() >= 3);
    CHECK(tables.front().name && std::string(tables.front().name) == "PPSA38500 01.002.001");
    CHECK(tables.front().titleId && std::string(tables.front().titleId) == "PPSA38500");
    CHECK(tables.front().audited);
    if (tables.size() >= 3) {
      CHECK(tables[1].name && std::string(tables[1].name) == "PPSA01547 01.003.001");
      CHECK(tables[1].titleId && std::string(tables[1].titleId) == "PPSA01547");
      CHECK(tables[1].audited);
      CHECK(tables[2].name && std::string(tables[2].name) == "PPSA38500 01.003.001");
      CHECK(tables[2].titleId && std::string(tables[2].titleId) == "PPSA38500");
      CHECK(tables[2].audited);
    }
    bool saw38500 = false, saw01547 = false, saw38500_1003 = false;
    for (const auto& t : tables) {
      const std::string name = t.name ? t.name : "";
      const std::string title = t.titleId ? t.titleId : "";
      if (name == "PPSA38500 01.002.001") {
        saw38500 = true;
        CHECK(title == "PPSA38500");
        CHECK(t.audited);
      } else if (name == "PPSA01547 01.003.001") {
        saw01547 = true;
        CHECK(title == "PPSA01547");
        CHECK(t.audited);
      } else if (name == "PPSA38500 01.003.001") {
        saw38500_1003 = true;
        CHECK(title == "PPSA38500");
        CHECK(t.audited);
      } else {
        continue;
      }
      SigValues v;
      CHECK(v.parse(t.text ? t.text : ""));
      CHECK(v.checks() >= size_t(SigValues::kMinVerifyChecks));
      CHECK(v.meta("complete") == "1");
      CHECK(v.meta("notrack_dual") == "1");
      CHECK(v.meta("title_id") == title);
    }
    CHECK(saw38500 && saw01547 && saw38500_1003);
  }

  // (g) PPSA01547 01.003.001 built-in (audited): live checks, audited gates, RELRO windows, and a
  // live RELRO-window bootstrap when the shared .bss tail windows are occupied
  {
    const BuiltinSigTable* t01547 = nullptr;
    for (const auto& t : builtinSigTables())
      if (t.name && std::string(t.name) == "PPSA01547 01.003.001") t01547 = &t;
    CHECK(t01547 != nullptr);
    if (t01547) {
      SigValues v;
      CHECK(v.parse(t01547->text ? t01547->text : ""));
      {
        FakeKernel k;
        FakeGame g(k);
        g.titleId_ = "PPSA01547";
        for (const auto& c : v.checkEntries()) g.put<uint64_t>(g.base + c.first, g.base + c.second);
        NativeSink s(g, k, builtinSigTableList());
        fakeTime(s);
        s.setTakeover(true);
        s.setSettingsMenu(true);
        PcmPipeline p(48000, {48000, 2});
        CHECK(s.prepare(p) && !s.sigsRefused());
        CHECK(s.sigsOrigin() == "PPSA01547 01.003.001");
        CHECK(s.sigsAudited());
        CHECK(s.noTrackEnabled());
        CHECK(s.iconSigsOk());
        CHECK(s.settingsSigsOk());
      }
      // RELRO bootstrap windows: exact PPSA01547 padding addresses, inside its RELRO page range.
      static constexpr uint64_t kPpsa01547Relro[NativeSink::kRelroGapChoices] = {
          0xA349E00, 0xA34A000, 0xA34A600, 0xA34A800, 0xA34AE00, 0xA34B100, 0xA34B400, 0xA34B800};
      uint64_t relro[NativeSink::kRelroGapChoices] = {};
      for (int k = 0; k < NativeSink::kRelroGapChoices; ++k) {
        const uint64_t w = NativeSink::gapFor(BSS_END_01547, NativeSink::kBssGapChoices + k);
        relro[k] = w;
        CHECK(w == kPpsa01547Relro[k]);
        CHECK(w >= 0xA349B50 && w < 0xA34C000);
        CHECK(w + 0x100 <= 0xA34C000);
      }
      for (int k = 0; k < NativeSink::kRelroGapChoices; ++k)
        for (int j = k + 1; j < NativeSink::kRelroGapChoices; ++j)
          CHECK(relro[k] + 0x100 <= relro[j] || relro[j] + 0x100 <= relro[k]);
      // Safe .bss pocket windows: 4 for PPSA01547 inside 0xE6E2B00..0xE6E3000, 256-byte aligned
      // and non-overlapping; none for PPSA38500.
      static constexpr uint64_t kPpsa01547SafeBss[NativeSink::kSafeBssGapChoices] = {
          0xE6E2C00, 0xE6E2D00, 0xE6E2E00, 0xE6E2B00};
      {
        const NativeSink::AuditedBuild* ab = NativeSink::auditedBuildForBss(BSS_END_01547);
        CHECK(ab == &NativeSink::kAuditedBuilds[1]);
        if (ab) {
          for (int k = 0; k < NativeSink::kSafeBssGapChoices; ++k) {
            const uint64_t w = ab->safeBssGaps[k];
            CHECK(w == kPpsa01547SafeBss[k]);
            CHECK(w >= 0xE6E2B00 && w + 0x100 <= 0xE6E3000);
            CHECK((w & 0xFF) == 0);
          }
          for (int k = 0; k < NativeSink::kSafeBssGapChoices; ++k)
            for (int j = k + 1; j < NativeSink::kSafeBssGapChoices; ++j)
              CHECK(ab->safeBssGaps[k] + 0x100 <= ab->safeBssGaps[j] ||
                    ab->safeBssGaps[j] + 0x100 <= ab->safeBssGaps[k]);
        }
        for (int k = 0; k < NativeSink::kSafeBssGapChoices; ++k)
          CHECK(NativeSink::kAuditedBuilds[0].safeBssGaps[k] == 0);
      }
      // The PPSA38500 01.002.001 RELRO windows are unchanged.
      for (int k = 0; k < NativeSink::kRelroGapChoices; ++k)
        CHECK(NativeSink::gapFor(BSS_END, NativeSink::kBssGapChoices + k) ==
              NativeSink::kAuditedBuilds[0].relroGaps[k]);

      // Live bootstrap: all six .bss tail windows are occupied, so the first PPSA01547 RELRO
      // window takes the bootstrap.
      {
        FakeKernel k;
        FakeGame g(k);
        g.titleId_ = "PPSA01547";
        g.bssEnd = BSS_END_01547;
        g.waveVtable = VT_01547;
        g.waveGenerate = GEN_01547;
        for (const auto& c : v.checkEntries()) g.put<uint64_t>(g.base + c.first, g.base + c.second);
        g.put<uint64_t>(g.base + GOT_MPROT_01547, MPROT);
        g.put<uint64_t>(g.base + GOT_ERR_01547, ERR);
        g.put<uint64_t>(g.base + g.waveVtable, g.base + g.waveGenerate);
        for (int i = 0; i < NativeSink::kGapChoices; ++i) {
          const uint64_t gap = NativeSink::gapFor(g.bssEnd, i);
          CHECK(gap != 0);
          if (gap) k.prot[g.base + gap] = 3;
        }
        setupRadio01547(g);
        for (int i = 0; i < NativeSink::kBssGapChoices; ++i) {
          const uint64_t gap = NativeSink::gapFor(g.bssEnd, i);
          CHECK(gap != 0);
          if (gap) g.put<uint64_t>(g.base + gap, kOccupiedGap);
        }
        NativeSink s(g, k, builtinSigTableList());
        fakeTime(s);
        PcmPipeline p(48000, {48000, 2});
        CHECK(s.prepare(p));
        CHECK(s.sigsAudited());
        s.step(10);
        CHECK(g.bootRuns == 1);
        CHECK(g.bootGap == g.base + 0xA349E00);
        CHECK(s.installed());
        for (int i = 0; i < NativeSink::kBssGapChoices; ++i) {
          const uint64_t gap = NativeSink::gapFor(g.bssEnd, i);
          CHECK(g.get<uint64_t>(g.base + gap) == kOccupiedGap);
          CHECK(!g.wroteIn(g.base + gap, g.base + gap + 0x100));
        }
      }

      // Live bootstrap with zero-filled .bss tail windows: ps5-fg-ng PR #281 reserves
      // 0xE6E2000..0xE6E4000 on PPSA01547 before writing non-zero bytes to 0xE6E2600, so the
      // shared tail windows read as empty while they are not ours (skipBssTail). They must never be
      // written or re-protected; the first RELRO window (0xA349E00) takes the bootstrap.
      {
        FakeKernel k;
        FakeGame g(k);
        g.titleId_ = "PPSA01547";
        g.bssEnd = BSS_END_01547;
        g.waveVtable = VT_01547;
        g.waveGenerate = GEN_01547;
        for (const auto& c : v.checkEntries()) g.put<uint64_t>(g.base + c.first, g.base + c.second);
        g.put<uint64_t>(g.base + GOT_MPROT_01547, MPROT);
        g.put<uint64_t>(g.base + GOT_ERR_01547, ERR);
        g.put<uint64_t>(g.base + g.waveVtable, g.base + g.waveGenerate);
        for (int i = 0; i < NativeSink::kGapChoices; ++i) {
          const uint64_t gap = NativeSink::gapFor(g.bssEnd, i);
          CHECK(gap != 0);
          if (gap) k.prot[g.base + gap] = 3;
        }
        setupRadio01547(g);
        for (int i = 0; i < NativeSink::kBssGapChoices; ++i) {
          const uint64_t gap = NativeSink::gapFor(g.bssEnd, i);
          CHECK(gap != 0);
          if (gap) CHECK(g.get<uint64_t>(g.base + gap) == 0);  // zero-filled, not occupied
        }
        NativeSink s(g, k, builtinSigTableList());
        fakeTime(s);
        PcmPipeline p(48000, {48000, 2});
        CHECK(s.prepare(p));
        CHECK(s.sigsAudited());
        s.step(10);
        CHECK(s.installed());
        CHECK(g.bootRuns == 1);
        CHECK(g.bootGap == g.base + 0xA349E00);
        for (int i = 0; i < NativeSink::kBssGapChoices; ++i) {
          const uint64_t gap = NativeSink::gapFor(g.bssEnd, i);
          CHECK(gap != 0);
          CHECK(!g.wroteIn(g.base + gap, g.base + gap + 0x100));
          CHECK(k.prot[g.base + gap] == 3);
        }
      }

      // Live bootstrap with ps5-fg-ng PR #281 occupying the whole RELRO tail
      // (0xA349B50..0xA34C000) and the upper .bss pocket free, while the shared .bss tail windows
      // are worst-case zero-filled too: the first safe .bss pocket window (0xE6E2C00) takes the
      // bootstrap; the occupied RELRO windows and the shared tail windows are never touched.
      {
        FakeKernel k;
        FakeGame g(k);
        g.titleId_ = "PPSA01547";
        g.bssEnd = BSS_END_01547;
        g.waveVtable = VT_01547;
        g.waveGenerate = GEN_01547;
        for (const auto& c : v.checkEntries()) g.put<uint64_t>(g.base + c.first, g.base + c.second);
        g.put<uint64_t>(g.base + GOT_MPROT_01547, MPROT);
        g.put<uint64_t>(g.base + GOT_ERR_01547, ERR);
        g.put<uint64_t>(g.base + g.waveVtable, g.base + g.waveGenerate);
        for (int i = 0; i < NativeSink::kGapChoices; ++i) {
          const uint64_t gap = NativeSink::gapFor(g.bssEnd, i);
          CHECK(gap != 0);
          if (gap) k.prot[g.base + gap] = 3;
        }
        const NativeSink::AuditedBuild* ab = NativeSink::auditedBuildForBss(g.bssEnd);
        CHECK(ab != nullptr);
        if (ab)
          for (int i = 0; i < NativeSink::kSafeBssGapChoices; ++i)
            if (ab->safeBssGaps[i]) k.prot[g.base + ab->safeBssGaps[i]] = 3;
        setupRadio01547(g);
        for (int i = 0; i < NativeSink::kRelroGapChoices; ++i) {
          const uint64_t w = NativeSink::gapFor(g.bssEnd, NativeSink::kBssGapChoices + i);
          CHECK(w != 0);
          if (w) g.put<uint64_t>(g.base + w, kOccupiedGap);
        }
        for (int i = 0; i < NativeSink::kBssGapChoices; ++i) {
          const uint64_t gap = NativeSink::gapFor(g.bssEnd, i);
          CHECK(gap != 0);
          if (gap) CHECK(g.get<uint64_t>(g.base + gap) == 0);  // zero-filled, not occupied
        }
        NativeSink s(g, k, builtinSigTableList());
        fakeTime(s);
        PcmPipeline p(48000, {48000, 2});
        CHECK(s.prepare(p));
        CHECK(s.sigsAudited());
        s.step(10);
        CHECK(s.installed());
        CHECK(g.bootRuns == 1);
        CHECK(g.bootGap == g.base + 0xE6E2C00);
        for (int i = 0; i < NativeSink::kRelroGapChoices; ++i) {
          const uint64_t w = NativeSink::gapFor(g.bssEnd, NativeSink::kBssGapChoices + i);
          if (w) {
            CHECK(g.get<uint64_t>(g.base + w) == kOccupiedGap);
            CHECK(!g.wroteIn(g.base + w, g.base + w + 0x100));
          }
        }
        for (int i = 0; i < NativeSink::kBssGapChoices; ++i) {
          const uint64_t gap = NativeSink::gapFor(g.bssEnd, i);
          if (gap) {
            CHECK(!g.wroteIn(g.base + gap, g.base + gap + 0x100));
            CHECK(k.prot[g.base + gap] == 3);
          }
        }
      }
    }
  }

  // (g2) PPSA38500 01.003.001 (assumed identical to PPSA01547 01.003.001, experimental and not
  // verified on that title): selects its own row by title, is audited, and gets the same RELRO
  // and safe .bss pocket windows as PPSA01547; failing live checks stay unaudited with no tail
  // windows and no install.
  {
    const BuiltinSigTable* t38500_1003 = nullptr;
    for (const auto& t : builtinSigTables())
      if (t.name && std::string(t.name) == "PPSA38500 01.003.001") t38500_1003 = &t;
    CHECK(t38500_1003 != nullptr);
    if (t38500_1003) {
      SigValues v;
      CHECK(v.parse(t38500_1003->text ? t38500_1003->text : ""));
      // The audited row for this title is the third entry, with PPSA01547's windows; the
      // bss-end-only lookup still finds PPSA01547 first.
      const NativeSink::AuditedBuild* row38500 = NativeSink::auditedBuildForBss(BSS_END_01547, "PPSA38500");
      CHECK(row38500 == &NativeSink::kAuditedBuilds[2]);
      CHECK(NativeSink::auditedBuildForBss(BSS_END_01547, "PPSA01547") == &NativeSink::kAuditedBuilds[1]);
      CHECK(NativeSink::auditedBuildForBss(BSS_END_01547) == &NativeSink::kAuditedBuilds[1]);
      CHECK(NativeSink::auditedBuildForBss(BSS_END_01547, "") == &NativeSink::kAuditedBuilds[1]);
      CHECK(NativeSink::auditedBuildForBss(BSS_END_01547, "PPSA99999") == &NativeSink::kAuditedBuilds[1]);
      if (row38500) {
        for (int k = 0; k < NativeSink::kRelroGapChoices; ++k)
          CHECK(row38500->relroGaps[k] == NativeSink::kAuditedBuilds[1].relroGaps[k]);
        for (int k = 0; k < NativeSink::kSafeBssGapChoices; ++k)
          CHECK(row38500->safeBssGaps[k] == NativeSink::kAuditedBuilds[1].safeBssGaps[k]);
      }
      // Selected and audited with the 01.003 memory image under title PPSA38500.
      {
        FakeKernel k;
        FakeGame g(k);
        g.titleId_ = "PPSA38500";
        for (const auto& c : v.checkEntries()) g.put<uint64_t>(g.base + c.first, g.base + c.second);
        NativeSink s(g, k, builtinSigTableList());
        fakeTime(s);
        s.setTakeover(true);
        s.setSettingsMenu(true);
        PcmPipeline p(48000, {48000, 2});
        CHECK(s.prepare(p) && !s.sigsRefused());
        CHECK(s.sigsOrigin() == "PPSA38500 01.003.001");
        CHECK(s.sigsAudited());
        CHECK(s.noTrackEnabled());
        CHECK(s.iconSigsOk());
        CHECK(s.settingsSigsOk());
      }
      // Live bootstrap on PPSA38500 01.003.001: occupied .bss tail -> first RELRO window;
      // occupied RELRO + zero-filled tail -> first safe .bss pocket window.
      auto checkBootstrap = [&v](bool relroOccupied, uint64_t expectGap) {
        FakeKernel k;
        FakeGame g(k);
        g.titleId_ = "PPSA38500";
        g.bssEnd = BSS_END_01547;
        g.waveVtable = VT_01547;
        g.waveGenerate = GEN_01547;
        for (const auto& c : v.checkEntries()) g.put<uint64_t>(g.base + c.first, g.base + c.second);
        g.put<uint64_t>(g.base + GOT_MPROT_01547, MPROT);
        g.put<uint64_t>(g.base + GOT_ERR_01547, ERR);
        g.put<uint64_t>(g.base + g.waveVtable, g.base + g.waveGenerate);
        for (int i = 0; i < NativeSink::kGapChoices; ++i) {
          const uint64_t gap = NativeSink::gapFor(g.bssEnd, i);
          CHECK(gap != 0);
          if (gap) k.prot[g.base + gap] = 3;
        }
        for (int i = 0; i < NativeSink::kSafeBssGapChoices; ++i) {
          const uint64_t w = NativeSink::kAuditedBuilds[2].safeBssGaps[i];
          if (w) k.prot[g.base + w] = 3;
        }
        setupRadio01547(g);
        if (relroOccupied) {
          for (int i = 0; i < NativeSink::kRelroGapChoices; ++i) {
            const uint64_t w = NativeSink::gapFor(g.bssEnd, NativeSink::kBssGapChoices + i);
            CHECK(w != 0);
            if (w) g.put<uint64_t>(g.base + w, kOccupiedGap);
          }
        } else {
          for (int i = 0; i < NativeSink::kBssGapChoices; ++i) {
            const uint64_t gap = NativeSink::gapFor(g.bssEnd, i);
            CHECK(gap != 0);
            if (gap) g.put<uint64_t>(g.base + gap, kOccupiedGap);
          }
        }
        NativeSink s(g, k, builtinSigTableList());
        fakeTime(s);
        PcmPipeline p(48000, {48000, 2});
        CHECK(s.prepare(p));
        CHECK(s.sigsAudited());
        s.step(10);
        CHECK(g.bootRuns == 1);
        CHECK(g.bootGap == g.base + expectGap);
        CHECK(s.installed());
      };
      checkBootstrap(false, 0xA349E00);
      checkBootstrap(true, 0xE6E2C00);
      // Some live checks failing: not audited, no tail/RELRO/safe windows, no install, no writes.
      {
        FakeKernel k;
        FakeGame g(k);
        g.titleId_ = "PPSA38500";
        g.bssEnd = BSS_END_01547;
        g.waveVtable = VT_01547;
        g.waveGenerate = GEN_01547;
        const auto& checks = v.checkEntries();
        CHECK(checks.size() > size_t(8));
        for (size_t i = 0; i < checks.size(); ++i)
          g.put<uint64_t>(g.base + checks[i].first, g.base + checks[i].second + (i < size_t(4) ? 1 : 0));
        const SigValues::Verdict verdict = v.verify(g, g.base);
        CHECK(verdict.kind == SigValues::Verdict::Kind::Match);
        CHECK(verdict.matched == verdict.total - 4 && verdict.matched < verdict.total);
        g.put<uint64_t>(g.base + GOT_MPROT_01547, MPROT);
        g.put<uint64_t>(g.base + GOT_ERR_01547, ERR);
        g.put<uint64_t>(g.base + g.waveVtable, g.base + g.waveGenerate);
        for (int i = 0; i < NativeSink::kGapChoices; ++i) {
          const uint64_t gap = NativeSink::gapFor(g.bssEnd, i);
          CHECK(gap != 0);
          if (gap) k.prot[g.base + gap] = 3;
        }
        for (int i = 0; i < NativeSink::kSafeBssGapChoices; ++i) {
          const uint64_t w = NativeSink::kAuditedBuilds[2].safeBssGaps[i];
          CHECK(w != 0);
          if (w) k.prot[g.base + w] = 3;
        }
        setupRadio01547(g);
        for (int i = 0; i < NativeSink::kBssGapChoices; ++i) {
          const uint64_t gap = NativeSink::gapFor(g.bssEnd, i);
          CHECK(gap != 0);
          if (gap) CHECK(g.get<uint64_t>(g.base + gap) == 0);  // zero-filled, not occupied
        }
        NativeSink s(g, k, builtinSigTableList());
        fakeTime(s);
        s.setTakeover(true);
        s.setSettingsMenu(true);
        PcmPipeline p(48000, {48000, 2});
        CHECK(!s.prepare(p) && !s.sigsRefused());
        CHECK(s.sigsOrigin() == "PPSA38500 01.003.001");
        CHECK(!s.sigsAudited());
        CHECK(s.noTrackEnabled());  // meta.notrack_dual=1 keeps the hook allowed; nothing installs
        CHECK(!s.settingsSigsOk());
        s.step(10);
        CHECK(!s.installed());
        CHECK(g.bootRuns == 0);
        for (int i = 0; i < NativeSink::kBssGapChoices; ++i) {
          const uint64_t gap = NativeSink::gapFor(g.bssEnd, i);
          if (gap) {
            CHECK(g.get<uint64_t>(g.base + gap) == 0);
            CHECK(!g.wroteIn(g.base + gap, g.base + gap + 0x100));
            CHECK(k.prot[g.base + gap] == 3);
          }
        }
        for (int i = 0; i < NativeSink::kRelroGapChoices; ++i) {
          const uint64_t w = NativeSink::kAuditedBuilds[2].relroGaps[i];
          CHECK(!g.wroteIn(g.base + w, g.base + w + 0x100));
        }
        for (int i = 0; i < NativeSink::kSafeBssGapChoices; ++i) {
          const uint64_t w = NativeSink::kAuditedBuilds[2].safeBssGaps[i];
          CHECK(w != 0);
          if (w) {
            CHECK(g.get<uint64_t>(g.base + w) == 0);
            CHECK(!g.wroteIn(g.base + w, g.base + w + 0x100));
            CHECK(k.prot[g.base + w] == 3);
          }
        }
      }
      // PPSA38500 01.002.001 still selects its own first row.
      {
        const BuiltinSigTable* t38500 = nullptr;
        for (const auto& t : builtinSigTables())
          if (t.name && std::string(t.name) == "PPSA38500 01.002.001") t38500 = &t;
        CHECK(t38500 != nullptr);
        if (t38500) {
          SigValues v0;
          CHECK(v0.parse(t38500->text ? t38500->text : ""));
          FakeKernel k;
          FakeGame g(k);
          g.titleId_ = "PPSA38500";
          for (const auto& c : v0.checkEntries()) g.put<uint64_t>(g.base + c.first, g.base + c.second);
          NativeSink s(g, k, builtinSigTableList());
          fakeTime(s);
          s.setTakeover(true);
          s.setSettingsMenu(true);
          PcmPipeline p(48000, {48000, 2});
          CHECK(s.prepare(p) && !s.sigsRefused());
          CHECK(s.sigsOrigin() == "PPSA38500 01.002.001");
          CHECK(s.sigsAudited());
          CHECK(s.noTrackEnabled());
          CHECK(s.settingsSigsOk());
          CHECK(NativeSink::auditedBuildForBss(BSS_END, "PPSA38500") == &NativeSink::kAuditedBuilds[0]);
        }
      }
    }
  }

  // (h) cross-title isolation: PPSA01547 checks under title PPSA38500 never select PPSA01547
  // (its checks/layout happen to be identical to PPSA38500 01.003.001's).
  {
    const BuiltinSigTable* t01547 = nullptr;
    for (const auto& t : builtinSigTables())
      if (t.name && std::string(t.name) == "PPSA01547 01.003.001") t01547 = &t;
    CHECK(t01547 != nullptr);
    if (t01547) {
      SigValues v;
      CHECK(v.parse(t01547->text ? t01547->text : ""));
      // Only the PPSA01547 table: skipped outright for title PPSA38500, nothing selected.
      {
        FakeKernel k;
        FakeGame g(k);
        g.titleId_ = "PPSA38500";
        for (const auto& c : v.checkEntries()) g.put<uint64_t>(g.base + c.first, g.base + c.second);
        std::vector<NativeSink::SigTable> tabs;
        tabs.push_back({"PPSA01547 01.003.001", v, "PPSA01547", true, true});
        NativeSink s(g, k, std::move(tabs));
        fakeTime(s);
        PcmPipeline p(48000, {48000, 2});
        CHECK(!s.prepare(p));
        CHECK(s.sigsOrigin().empty());
        CHECK(s.sigsRefused());
        CHECK(!s.noTrackEnabled());
      }
      // All built-ins: the matching PPSA38500 01.003.001 table wins, never PPSA01547.
      {
        FakeKernel k;
        FakeGame g(k);
        g.titleId_ = "PPSA38500";
        for (const auto& c : v.checkEntries()) g.put<uint64_t>(g.base + c.first, g.base + c.second);
        NativeSink s(g, k, builtinSigTableList());
        fakeTime(s);
        PcmPipeline p(48000, {48000, 2});
        CHECK(s.prepare(p));
        CHECK(s.sigsOrigin() == "PPSA38500 01.003.001");
        CHECK(s.sigsOrigin() != "PPSA01547 01.003.001");
      }
    }
  }

  // (i) synthetic unaudited PPSA01547 builds: no RELRO windows, and the RELRO gate in resolve()
  // refuses them for a checked but unaudited table even with the real bss end.
  {
    const BuiltinSigTable* t01547 = nullptr;
    for (const auto& t : builtinSigTables())
      if (t.name && std::string(t.name) == "PPSA01547 01.003.001") t01547 = &t;
    CHECK(t01547 != nullptr);
    if (t01547) {
      const std::string baseText = t01547->text ? t01547->text : "";
      auto runCase = [&baseText](const char* from, const char* to, const char* from2, const char* to2,
                                 uint64_t bssEnd, bool expectPrepare) {
        std::string text = baseText;
        auto replaceLine = [&text](const char* f, const char* r) {
          const std::string needle = f;
          const size_t at = text.find(needle);
          CHECK(at != std::string::npos);
          if (at != std::string::npos) text.replace(at, needle.size(), r);
        };
        replaceLine(from, to);
        if (from2) replaceLine(from2, to2);
        SigValues v;
        CHECK(v.parse(text));
        FakeKernel k;
        FakeGame g(k);
        g.titleId_ = "PPSA01547";
        g.bssEnd = bssEnd;
        g.waveVtable = VT_01547;
        g.waveGenerate = GEN_01547;
        for (const auto& c : v.checkEntries()) g.put<uint64_t>(g.base + c.first, g.base + c.second);
        uint64_t gotMprotRva = 0, gotErrRva = 0;
        CHECK(v.get("import.sceKernelMprotect", gotMprotRva) && v.get("import.__error", gotErrRva));
        g.put<uint64_t>(g.base + gotMprotRva, MPROT);
        g.put<uint64_t>(g.base + gotErrRva, ERR);
        g.put<uint64_t>(g.base + g.waveVtable, g.base + g.waveGenerate);
        for (int i = 0; i < NativeSink::kGapChoices; ++i) {
          const uint64_t gap = NativeSink::gapFor(bssEnd, i);
          if (gap) k.prot[g.base + gap] = 3;
        }
        for (int i = 0; i < NativeSink::kSafeBssGapChoices; ++i) {
          const uint64_t w = NativeSink::kAuditedBuilds[1].safeBssGaps[i];
          if (w) k.prot[g.base + w] = 3;
        }
        setupRadio01547(g);
        for (int i = 0; i < NativeSink::kBssGapChoices; ++i) {
          const uint64_t gap = NativeSink::gapFor(bssEnd, i);
          CHECK(gap != 0);
          if (gap) g.put<uint64_t>(g.base + gap, kOccupiedGap);
        }
        std::vector<NativeSink::SigTable> tabs;
        tabs.push_back({"synthetic PPSA01547", std::move(v), "PPSA01547", false, false});
        NativeSink s(g, k, std::move(tabs));
        fakeTime(s);
        s.setTakeover(true);
        s.setSettingsMenu(true);  // the settings gate: !settingsSigsOk() also keeps the menu uninstalled
        PcmPipeline p(48000, {48000, 2});
        CHECK(s.prepare(p) == expectPrepare && !s.sigsRefused());
        CHECK(s.sigsOrigin() == "synthetic PPSA01547");
        CHECK(!s.sigsAudited());
        CHECK(!s.settingsSigsOk());
        s.step(10);
        CHECK(!s.installed());
        CHECK(g.bootRuns == 0);
        for (int i = 0; i < NativeSink::kBssGapChoices; ++i) {
          const uint64_t gap = NativeSink::gapFor(bssEnd, i);
          CHECK(g.get<uint64_t>(g.base + gap) == kOccupiedGap);
        }
        for (int i = 0; i < NativeSink::kRelroGapChoices; ++i) {
          const uint64_t w = NativeSink::kAuditedBuilds[1].relroGaps[i];
          CHECK(!g.wroteIn(g.base + w, g.base + w + 0x100));
        }
        for (int i = 0; i < NativeSink::kSafeBssGapChoices; ++i) {
          const uint64_t w = NativeSink::kAuditedBuilds[1].safeBssGaps[i];
          CHECK(w != 0);
          if (w) {
            CHECK(!g.wroteIn(g.base + w, g.base + w + 0x100));
            CHECK(k.prot[g.base + w] == 3);
          }
        }
      };
      // (i1) shifted bss end on a different 16 KiB page: not one of the audited builds, but the
      // title-based skipBssTail check is scoped to PPSA01547's .bss page (0xE6E0000..0xE6E4000),
      // so 0xE6E5000 leaves the six .bss tail windows as candidates (resolve() succeeds), while
      // the RELRO windows and the safe .bss pocket windows are still denied (ab is null).
      CHECK(NativeSink::gapFor(0xE6E5000, NativeSink::kBssGapChoices) == 0);
      runCase("image.bss_end=0xe6e1da8", "image.bss_end=0xe6e5000", nullptr, nullptr, 0xE6E5000, true);

      // (i1b) near-shift bss end (8 bytes off PPSA01547's audited 0xe6e1da8), built-in PPSA01547
      // table with all live checks matching, and ZERO-FILLED .bss tail windows mapped RWX: the
      // title id still fails the tail closed (skipBss), and ab is null so the safe .bss pocket
      // windows and RELRO windows stay closed too: resolve() refuses with no writes at all.
      {
        std::string text = baseText;
        const std::string needle = "image.bss_end=0xe6e1da8";
        const size_t at = text.find(needle);
        CHECK(at != std::string::npos);
        if (at != std::string::npos) text.replace(at, needle.size(), "image.bss_end=0xe6e1db0");
        SigValues v;
        CHECK(v.parse(text));
        FakeKernel k;
        FakeGame g(k);
        constexpr uint64_t kNearBssEnd = 0xE6E1DB0;
        g.titleId_ = "PPSA01547";
        g.bssEnd = kNearBssEnd;
        g.waveVtable = VT_01547;
        g.waveGenerate = GEN_01547;
        for (const auto& c : v.checkEntries()) g.put<uint64_t>(g.base + c.first, g.base + c.second);
        uint64_t gotMprotRva = 0, gotErrRva = 0;
        CHECK(v.get("import.sceKernelMprotect", gotMprotRva) && v.get("import.__error", gotErrRva));
        g.put<uint64_t>(g.base + gotMprotRva, MPROT);
        g.put<uint64_t>(g.base + gotErrRva, ERR);
        g.put<uint64_t>(g.base + g.waveVtable, g.base + g.waveGenerate);
        for (int i = 0; i < NativeSink::kBssGapChoices; ++i) {
          const uint64_t gap = NativeSink::gapFor(kNearBssEnd, i);
          CHECK(gap != 0);
          if (gap) {
            CHECK(k.prot[g.base + gap] != 3);
            k.prot[g.base + gap] = 3;  // mapped RWX and zero-filled: would look free if offered
            CHECK(g.get<uint64_t>(g.base + gap) == 0);
          }
        }
        for (int i = 0; i < NativeSink::kRelroGapChoices; ++i) {
          const uint64_t w = NativeSink::kAuditedBuilds[1].relroGaps[i];
          if (w) k.prot[g.base + w] = 3;
        }
        for (int i = 0; i < NativeSink::kSafeBssGapChoices; ++i) {
          const uint64_t w = NativeSink::kAuditedBuilds[1].safeBssGaps[i];
          CHECK(w != 0);
          if (w) k.prot[g.base + w] = 3;
        }
        setupRadio01547(g);
        std::vector<NativeSink::SigTable> tabs;
        tabs.push_back({"PPSA01547 shifted bss_end", std::move(v), "PPSA01547", true, true});
        NativeSink s(g, k, std::move(tabs));
        fakeTime(s);
        s.setTakeover(true);
        s.setSettingsMenu(true);
        PcmPipeline p(48000, {48000, 2});
        CHECK(!s.prepare(p) && !s.sigsRefused());
        CHECK(s.sigsOrigin() == "PPSA01547 shifted bss_end");
        CHECK(!s.sigsAudited());
        CHECK(!s.settingsSigsOk());
        s.step(10);
        CHECK(!s.installed());
        CHECK(g.bootRuns == 0);
        CHECK(g.writes == 0);
        for (int i = 0; i < NativeSink::kBssGapChoices; ++i) {
          const uint64_t gap = NativeSink::gapFor(kNearBssEnd, i);
          CHECK(gap != 0);
          if (i == 0) CHECK(gap == 0xE6E2600);
          if (i == 1) CHECK(gap == 0xE6E2400);
          if (gap) {
            CHECK(g.get<uint64_t>(g.base + gap) == 0);
            CHECK(!g.wroteIn(g.base + gap, g.base + gap + 0x100));
            CHECK(k.prot[g.base + gap] == 3);
          }
        }
        for (int i = 0; i < NativeSink::kRelroGapChoices; ++i) {
          const uint64_t w = NativeSink::kAuditedBuilds[1].relroGaps[i];
          if (w) CHECK(!g.wroteIn(g.base + w, g.base + w + 0x100));
        }
        for (int i = 0; i < NativeSink::kSafeBssGapChoices; ++i) {
          const uint64_t w = NativeSink::kAuditedBuilds[1].safeBssGaps[i];
          CHECK(w != 0);
          if (w) {
            CHECK(!g.wroteIn(g.base + w, g.base + w + 0x100));
            CHECK(k.prot[g.base + w] == 3);
          }
        }
      }
      // (i2) real bss end, shifted GOT entries: resolve()'s RELRO gate blocks the RELRO fallback and
      // the PPSA01547 .bss tail is always skipped (skipBssTail), so gaps_ is empty: resolve() refuses.
      runCase("import.sceKernelMprotect=0xa346aa0", "import.sceKernelMprotect=0xa346ab0",
              "import.__error=0xa3466e0", "import.__error=0xa3466f0", BSS_END_01547, false);
      // (i3) real bss end and real GOT entries, only station_current_track shifted: the core image
      // facts match but the audited fact does not, so the RELRO fallback stays closed and the
      // PPSA01547 .bss tail is never used: gaps_ is empty and resolve() refuses.
      runCase("station_current_track=0xf9c0b0", "station_current_track=0xf9c0c0", nullptr, nullptr,
              BSS_END_01547, false);

      // (i4) built-in PPSA01547 01.003.001 (marked audited) with 4 of its 36 live checks corrupted:
      // 32/36 still matches (>= 3/4) but not 100%, so the audited gates (audited, settings menu, RELRO
      // fallback) stay off. Its six .bss tail windows are coincidentally zero-filled (inside
      // ps5-fg-ng's reserved 0xE6E2000..0xE6E4000 space): skipBssTail must still exclude them, and
      // with the RELRO fallback and the safe .bss pocket windows denied too gaps_ is empty, so
      // resolve() refuses cleanly with no writes.
      {
        SigValues bv;
        CHECK(bv.parse(baseText));
        CHECK(bv.checks() >= size_t(SigValues::kMinVerifyChecks));
        FakeKernel k;
        FakeGame g(k);
        g.titleId_ = "PPSA01547";
        g.bssEnd = BSS_END_01547;
        g.waveVtable = VT_01547;
        g.waveGenerate = GEN_01547;
        const auto& checks = bv.checkEntries();
        for (size_t i = 0; i < checks.size(); ++i)
          g.put<uint64_t>(g.base + checks[i].first, g.base + checks[i].second + (i < size_t(4) ? 1 : 0));
        const SigValues::Verdict verdict = bv.verify(g, g.base);
        CHECK(verdict.kind == SigValues::Verdict::Kind::Match);
        CHECK(verdict.matched == verdict.total - 4 && verdict.matched < verdict.total);
        g.put<uint64_t>(g.base + GOT_MPROT_01547, MPROT);
        g.put<uint64_t>(g.base + GOT_ERR_01547, ERR);
        g.put<uint64_t>(g.base + g.waveVtable, g.base + g.waveGenerate);
        for (int i = 0; i < NativeSink::kGapChoices; ++i) {
          const uint64_t gap = NativeSink::gapFor(g.bssEnd, i);
          CHECK(gap != 0);
          if (gap) k.prot[g.base + gap] = 3;
        }
        for (int i = 0; i < NativeSink::kSafeBssGapChoices; ++i) {
          const uint64_t w = NativeSink::kAuditedBuilds[1].safeBssGaps[i];
          CHECK(w != 0);
          if (w) k.prot[g.base + w] = 3;
        }
        setupRadio01547(g);
        for (int i = 0; i < NativeSink::kBssGapChoices; ++i) {
          const uint64_t gap = NativeSink::gapFor(g.bssEnd, i);
          CHECK(gap != 0);
          if (gap) CHECK(g.get<uint64_t>(g.base + gap) == 0);  // zero-filled, not occupied
        }
        NativeSink s(g, k, builtinSigTableList());
        fakeTime(s);
        s.setTakeover(true);
        s.setSettingsMenu(true);
        PcmPipeline p(48000, {48000, 2});
        CHECK(!s.prepare(p) && !s.sigsRefused());
        CHECK(s.sigsOrigin() == "PPSA01547 01.003.001");
        CHECK(!s.sigsAudited());
        CHECK(!s.settingsSigsOk());
        s.step(10);
        CHECK(!s.installed());
        CHECK(g.bootRuns == 0);
        for (int i = 0; i < NativeSink::kBssGapChoices; ++i) {
          const uint64_t gap = NativeSink::gapFor(g.bssEnd, i);
          CHECK(gap != 0);
          if (gap) {
            CHECK(g.get<uint64_t>(g.base + gap) == 0);
            CHECK(!g.wroteIn(g.base + gap, g.base + gap + 0x100));
            CHECK(k.prot[g.base + gap] == 3);
          }
        }
        for (int i = 0; i < NativeSink::kRelroGapChoices; ++i) {
          const uint64_t w = NativeSink::kAuditedBuilds[1].relroGaps[i];
          CHECK(!g.wroteIn(g.base + w, g.base + w + 0x100));
        }
        for (int i = 0; i < NativeSink::kSafeBssGapChoices; ++i) {
          const uint64_t w = NativeSink::kAuditedBuilds[1].safeBssGaps[i];
          CHECK(w != 0);
          if (w) {
            CHECK(g.get<uint64_t>(g.base + w) == 0);
            CHECK(!g.wroteIn(g.base + w, g.base + w + 0x100));
            CHECK(k.prot[g.base + w] == 3);
          }
        }
      }

      // (i5) checked external unaudited table matching all eight core PPSA38500 facts (bss end, both
      // libkernel GOT entries, wave vtable/GenerateFrame, audio engine, radio manager, mixer) plus
      // 100% live checks, with no station_current_track: resolve() cannot promote it to audited, so
      // the RELRO windows stay closed even though coreOk holds; with all six .bss tail windows
      // occupied there is no free bootstrap window and nothing is written.
      {
        FakeKernel k;
        FakeGame g(k);
        setupGame(g, k);
        for (int i = 0; i < NativeSink::kBssGapChoices; ++i) {
          const uint64_t gap = NativeSink::gapFor(BSS_END, i);
          CHECK(gap != 0);
          if (gap) g.put<uint64_t>(g.base + gap, kOccupiedGap);
        }
        SigValues v;
        CHECK(v.parse(baseKeys() + kChecks));
        std::vector<NativeSink::SigTable> tabs;
        tabs.push_back({"external unaudited", std::move(v), "", false, false});
        NativeSink s(g, k, std::move(tabs));
        fakeTime(s);
        s.setSettingsMenu(true);
        PcmPipeline p(48000, {48000, 2});
        CHECK(s.prepare(p) && !s.sigsRefused());
        CHECK(s.sigsOrigin() == "external unaudited");
        CHECK(!s.sigsAudited());
        CHECK(!s.settingsSigsOk());
        s.step(10);
        CHECK(!s.installed());
        CHECK(g.bootRuns == 0);
        for (int i = 0; i < NativeSink::kBssGapChoices; ++i) {
          const uint64_t gap = NativeSink::gapFor(BSS_END, i);
          CHECK(gap != 0);
          if (gap) {
            CHECK(g.get<uint64_t>(g.base + gap) == kOccupiedGap);
            CHECK(!g.wroteIn(g.base + gap, g.base + gap + 0x100));
          }
        }
        for (int i = 0; i < NativeSink::kRelroGapChoices; ++i) {
          const uint64_t w = NativeSink::kAuditedBuilds[0].relroGaps[i];
          CHECK(!g.wroteIn(g.base + w, g.base + w + 0x100));
          CHECK(g.get<uint64_t>(g.base + w) == 0);
          CHECK(k.prot[g.base + w] == 3);
        }
      }
    }
  }

  if (g_fail) return std::fprintf(stderr, "%d check(s) failed\n", g_fail), 1;
  std::puts("multi_version: all checks passed");
  return 0;
}
