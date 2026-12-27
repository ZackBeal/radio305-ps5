// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 ZackBeal
#undef NDEBUG
#include <cassert>
#include <sys/mman.h>

#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>
#include <utility>
#include <vector>

#include "game/game_memory.hpp"
#include "game/settings/settings_abi.h"
#include "game/settings/settings_bin.h"
#include "game/settings_menu.hpp"

// Real x86-64 execution: fake game functions and the Radio 305 block share one RWX arena,
// so SettingsMenu patches the fake entries for real and the installed stub runs for real.
namespace {

int g_fail = 0;
#define CHECK(c)                                       \
  do {                                                 \
    if (!(c)) {                                        \
      std::fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); \
      ++g_fail;                                        \
    }                                                  \
  } while (0)

constexpr size_t kArenaSize = 0x80000;  // 512 KiB
constexpr uint32_t kTextLookupOff = 0x0000;
constexpr uint32_t kRecorderOff = 0x0100;
constexpr uint32_t kForeignTextStubOff = 0x0200;
constexpr uint32_t kForeignTabStubOff = 0x0210;
constexpr uint32_t kStockTabStubOff = 0x0220;
constexpr uint32_t kThirdTabStubOff = 0x0230;
constexpr uint32_t kTabPopulateOff = 0x0300;
constexpr uint32_t kMgrOff = 0x0400;
constexpr uint32_t kNosaveHelperOff = 0x0900;
constexpr uint32_t kNosaveSlotOff = 0x0980;
constexpr uint32_t kTextSaveOff = 0x0A00;  // rdi, rsi, rdx, rcx, r8, r9, count (u64 each)
constexpr uint32_t kPoolGlobalOff = 0xB000;
constexpr uint32_t kPoolHdrOff = 0xB008;
constexpr uint32_t kAttrsOff = 0xB100;
constexpr uint32_t kLiveTextVtableOff = 0xB200;
constexpr uint32_t kRowVtableOff = 0xB300;
constexpr uint32_t kCommitRetOff = 0xB400;
constexpr uint32_t kBlockOff = 0xC000;
constexpr uint64_t kStockSentinel = 0x12345678;
constexpr uint64_t kForeignSentinel = 0x5EED1234;

uint8_t* g_arena = nullptr;
uint64_t g_rowVtableVa = 0;
uint8_t g_origText[8] = {};
uint8_t g_origTab[8] = {};

uint64_t va(uint32_t off) { return uint64_t(g_arena) + off; }
void put32(uint32_t off, uint32_t v) { std::memcpy(g_arena + off, &v, 4); }
void put64(uint32_t off, uint64_t v) { std::memcpy(g_arena + off, &v, 8); }
uint32_t get32(uint32_t off) { uint32_t v = 0; std::memcpy(&v, g_arena + off, 4); return v; }
uint32_t attrHash(int i) { return get32(kAttrsOff + uint32_t(i) * 4); }

class LocalMemory final : public sr::GameMemory {
 public:
  bool attach() override { return true; }
  bool attached() const override { return true; }
  bool read(uint64_t v, void* d, size_t n) override {
    if (failReadTimes_ > 0 && v == failReadVa_) { --failReadTimes_; return false; }
    std::memcpy(d, reinterpret_cast<void*>(v), n);
    return true;
  }
  bool write(uint64_t v, const void* s, size_t n) override {
    ++writes;
    if (failTimes_ > 0 && v == failVa_) { --failTimes_; return false; }
    std::memcpy(reinterpret_cast<void*>(v), s, n);
    return true;
  }
  void failNextWriteTo(uint64_t v, int times = 1) { failVa_ = v; failTimes_ = times; }
  void failNextReadFrom(uint64_t v, int times = 1) { failReadVa_ = v; failReadTimes_ = times; }
  void clearFail() { failVa_ = 0; failTimes_ = 0; failReadVa_ = 0; failReadTimes_ = 0; }
  int writes = 0;
 private:
  uint64_t failVa_ = 0;
  int failTimes_ = 0;
  uint64_t failReadVa_ = 0;
  int failReadTimes_ = 0;
};

int g_stockTabCalls = 0;
void* g_stockTabAdder = nullptr;
void* g_stockTabEnum = nullptr;
uint64_t g_stockTabArg3 = 0;
uint64_t g_stockTabArg4 = 0;
void stockTabEnum(void* adder, void* desc, uint64_t arg3, uint64_t arg4) {
  ++g_stockTabCalls; g_stockTabAdder = adder; g_stockTabEnum = desc;
  g_stockTabArg3 = arg3; g_stockTabArg4 = arg4;
}

int g_foreignTabCalls = 0;
void* g_foreignTabAdder = nullptr;
void* g_foreignTabEnum = nullptr;
void foreignTabEnum(void* adder, void* desc, uint64_t arg3, uint64_t arg4) {
  ++g_foreignTabCalls; g_foreignTabAdder = adder; g_foreignTabEnum = desc;
  stockTabEnum(adder, desc, arg3, arg4);  // a chaining mod forwards to the stock step
}

int g_thirdTabCalls = 0;
void thirdTabEnum(void*, void*, uint64_t, uint64_t) { ++g_thirdTabCalls; }

uint64_t g_foreignTextRegs[4] = {};
int g_foreignTextCalls = 0;
uint64_t foreignTextLookup(uint64_t a, uint64_t b, uint64_t c, uint64_t d) {
  ++g_foreignTextCalls;
  g_foreignTextRegs[0] = a; g_foreignTextRegs[1] = b;
  g_foreignTextRegs[2] = c; g_foreignTextRegs[3] = d;
  return kForeignSentinel;
}

int g_dtorCalled = 0;
void trapDtor(void*) { ++g_dtorCalled; }
uint64_t dummyFn(uint64_t, uint64_t, uint64_t, uint64_t) { return 0; }
const char* fakeGetString(void* obj) {
  return *reinterpret_cast<const char* const*>(static_cast<char*>(obj) + 8);
}

struct RecordedRow {
  void* adder = nullptr;
  void* wrapper = nullptr;
  void* provider = nullptr;
  bool shapeOk = false;
  void* attrPtr[SR_ATTR_COUNT] = {};
  uint32_t cat[2] = {}, sec[2] = {};
  uint32_t title = 0, desc = 0, sort = 0;
  uint8_t widgetKind = 0;
  uint32_t widgetAux = 0;
  uint32_t uMin = 0, uMax = 0, uStep = 0;
  int32_t sMin = 0, sMax = 0, sStep = 0;
  uint32_t nosave = 0;
};
std::vector<RecordedRow> g_rows;
void* g_lastAddRowCtx = nullptr;

// Fake 6-hop closure chain resolved from enumDesc (arg 1) by the stub:
// enumDesc -> head -> p0 -> p1 -> p2 -> p3 -> p4 -> leaf { adderCtx, addRowFn }.
// adderCtx layout: u64[0]=0, u64[1]=0, u32 tabHash at +0x10, mgr at +0x18.
struct FakeClosureChain {
  struct AdderCtx {
    uint64_t words[2] = {0, 0};
    uint32_t tabHash = 0;
    uint32_t pad = 0;
    uint64_t mgr = 0;
  };
  struct Leaf {
    uint64_t adderCtxPtr = 0;
    uint64_t invoke = 0;
  };
  AdderCtx adderCtx{};
  Leaf leaf{};
  uint64_t p4 = 0;
  uint64_t p3 = 0;
  uint64_t p2 = 0;
  uint64_t p1 = 0;
  uint64_t p0 = 0;
  uint64_t head = 0;
  void init(uint32_t tabHashValue, uint64_t mgrVa, uint64_t addRowFnVa) {
    adderCtx.words[0] = 0;
    adderCtx.words[1] = 0;
    adderCtx.tabHash = tabHashValue;
    adderCtx.pad = 0;
    adderCtx.mgr = mgrVa;
    leaf.adderCtxPtr = uint64_t(reinterpret_cast<void*>(&adderCtx));
    leaf.invoke = addRowFnVa;
    p4 = uint64_t(reinterpret_cast<void*>(&leaf));
    p3 = uint64_t(reinterpret_cast<void*>(&p4));
    p2 = uint64_t(reinterpret_cast<void*>(&p3));
    p1 = uint64_t(reinterpret_cast<void*>(&p2));
    p0 = uint64_t(reinterpret_cast<void*>(&p1));
    head = uint64_t(reinterpret_cast<void*>(&p0));
  }
};

template <class T>
T readT(const void* p) { T v{}; if (p) std::memcpy(&v, p, sizeof v); return v; }

void fakeAddRow(void* adderCtx, void* wrapper) {
  g_lastAddRowCtx = adderCtx;
  RecordedRow r;
  r.adder = adderCtx;
  r.wrapper = wrapper;
  auto* w = static_cast<uint8_t*>(wrapper);
  auto w64 = [&](size_t o) { return readT<uint64_t>(w + o); };
  // wrapper+0x00 points at its own +0x18 slot, +0x08 is 0, +0x10 is the value slot,
  // +0x18 is the row vtable, +0x20 points at the embedded member desc at +0x28;
  // memberDesc+0x10 (wrapper+0x38) is 0 and memberDesc+0x1E (wrapper+0x46) is 0x04.
  uint8_t* memberDesc = w + 0x28;
  r.shapeOk = w64(0x00) == uint64_t(wrapper) + 0x18 && w64(0x08) == 0 && w64(0x10) != 0 &&
              w64(0x18) == g_rowVtableVa && w64(0x20) == uint64_t(wrapper) + 0x28 &&
              readT<uint64_t>(memberDesc + 0x10) == 0 && memberDesc[0x1E] == 0x04;
  r.provider = reinterpret_cast<void*>(w64(0x28));
  if (r.provider) {
    const uint64_t vt = readT<uint64_t>(r.provider);
    using Query = const void* (*)(const void*, uint32_t);
    auto* q = vt ? reinterpret_cast<Query*>(vt) : nullptr;
    Query query = q ? q[1] : nullptr;
    CHECK(query != nullptr);
    if (query)
      for (int i = 0; i < SR_ATTR_COUNT; ++i) r.attrPtr[i] = const_cast<void*>(query(r.provider, attrHash(i)));
  }
  if (r.attrPtr[SR_ATTR_CATEGORY]) std::memcpy(r.cat, r.attrPtr[SR_ATTR_CATEGORY], sizeof r.cat);
  if (r.attrPtr[SR_ATTR_SECTION]) std::memcpy(r.sec, r.attrPtr[SR_ATTR_SECTION], sizeof r.sec);
  r.title = readT<uint32_t>(r.attrPtr[SR_ATTR_TITLE]);
  r.desc = readT<uint32_t>(r.attrPtr[SR_ATTR_DESC]);
  r.sort = readT<uint32_t>(r.attrPtr[SR_ATTR_SORT]);
  if (r.attrPtr[SR_ATTR_WIDGET]) {
    auto* widget = static_cast<const SettingsWidgetAttr*>(r.attrPtr[SR_ATTR_WIDGET]);
    r.widgetKind = widget->kind; r.widgetAux = widget->aux;
  }
  r.uMin = readT<uint32_t>(r.attrPtr[SR_ATTR_UMIN]);
  r.uMax = readT<uint32_t>(r.attrPtr[SR_ATTR_UMAX]);
  r.uStep = readT<uint32_t>(r.attrPtr[SR_ATTR_USTEP]);
  r.sMin = readT<int32_t>(r.attrPtr[SR_ATTR_SMIN]);
  r.sMax = readT<int32_t>(r.attrPtr[SR_ATTR_SMAX]);
  r.sStep = readT<int32_t>(r.attrPtr[SR_ATTR_SSTEP]);
  r.nosave = readT<uint32_t>(r.attrPtr[SR_ATTR_NOSAVE]);
  g_rows.push_back(r);
}
uint64_t fakeAddRowVa() { return uint64_t(reinterpret_cast<void*>(&fakeAddRow)); }

void resetCounters() {
  g_stockTabCalls = g_foreignTabCalls = g_thirdTabCalls = g_foreignTextCalls = 0;
  g_stockTabAdder = g_stockTabEnum = g_foreignTabAdder = g_foreignTabEnum = nullptr;
  g_stockTabArg3 = g_stockTabArg4 = 0;
  for (auto& x : g_foreignTextRegs) x = 0;
  g_dtorCalled = 0;
  g_lastAddRowCtx = nullptr;
  g_rows.clear();
}
// Sets r12=settingsMgr, rdi=enumSource, rsi=enumDesc (&chain.head) and calls the tab_populate
// VA, so the patched E8 at that VA is the instruction under test. Args: rdi=tabVa,
// rsi=enumSource, rdx=enumDesc, rcx=mgr.
__asm__(
    ".text\n"
    ".globl settings_test_call_tab_populate\n"
    "settings_test_call_tab_populate:\n"
    "pushq %rbx\n"
    "pushq %r12\n"
    "subq $8, %rsp\n"
    "movq %rdi, %rbx\n"
    "movq %rcx, %r12\n"
    "movq %rsi, %rdi\n"
    "movq %rdx, %rsi\n"
    "call *%rbx\n"
    "addq $8, %rsp\n"
    "popq %r12\n"
    "popq %rbx\n"
    "ret\n");
extern "C" void settings_test_call_tab_populate(void* tabVa, void* adder, void* desc, void* mgr);

// Same, plus explicit rdx/rcx values for the stock enum step (wrapper args r8/r9).
__asm__(
    ".text\n"
    ".globl settings_test_call_tab_populate4\n"
    "settings_test_call_tab_populate4:\n"
    "pushq %rbx\n"
    "pushq %r12\n"
    "subq $8, %rsp\n"
    "movq %rdi, %rbx\n"
    "movq %rcx, %r12\n"
    "movq %rsi, %rdi\n"
    "movq %rdx, %rsi\n"
    "movq %r8, %rdx\n"
    "movq %r9, %rcx\n"
    "call *%rbx\n"
    "addq $8, %rsp\n"
    "popq %r12\n"
    "popq %rbx\n"
    "ret\n");
extern "C" void settings_test_call_tab_populate4(void* tabVa, void* adder, void* desc, void* mgr,
                                                  uint64_t arg3, uint64_t arg4);

// Calls fn with six SysV integer/pointer args in rdi, rsi, rdx, rcx, r8, r9.
// Wrapper args: rdi=fn, rsi..r9=a1..a5, stack slot at entry=a6 (16(%rsp) after the push).
__asm__(
    ".text\n"
    ".globl settings_test_call_text6\n"
    "settings_test_call_text6:\n"
    "pushq %rbx\n"
    "movq %rdi, %rbx\n"
    "movq %rsi, %rdi\n"
    "movq %rdx, %rsi\n"
    "movq %rcx, %rdx\n"
    "movq %r8, %rcx\n"
    "movq %r9, %r8\n"
    "movq 16(%rsp), %r9\n"
    "call *%rbx\n"
    "popq %rbx\n"
    "ret\n");
extern "C" uint64_t settings_test_call_text6(void* fn, uint64_t a1, uint64_t a2, uint64_t a3,
                                             uint64_t a4, uint64_t a5, uint64_t a6);

int64_t rel32(uint32_t siteOffPlusLen, uint32_t targetOff) {
  const int64_t d = int64_t(targetOff) - int64_t(siteOffPlusLen);
  assert(d >= INT32_MIN && d <= INT32_MAX);
  return d;
}
void putRel32(uint32_t dispOff, uint32_t insnEndOff, uint32_t targetOff) {
  const int32_t d = static_cast<int32_t>(rel32(insnEndOff, targetOff));
  std::memcpy(g_arena + dispOff, &d, 4);
}
void putIndirectStub(uint32_t off, const void* fn) {  // jmp *abs64
  const uint8_t code[] = {0xFF, 0x25, 0x00, 0x00, 0x00, 0x00};
  std::memcpy(g_arena + off, code, sizeof code);
  const uint64_t target = uint64_t(fn);
  std::memcpy(g_arena + off + 6, &target, 8);
}
void putCallOrJmp(uint32_t off, uint8_t opcode, uint32_t targetOff) {  // E8/E9 rel32
  g_arena[off] = opcode;
  putRel32(off + 1, off + 5, targetOff);
}

void setupArena(bool foreign) {
  std::memset(g_arena, 0, kArenaSize);
  g_rowVtableVa = va(kRowVtableOff);
  // Stock text recorder: record rdi/rsi/rdx/rcx/r8/r9, bump count, return the sentinel.
  {
    uint32_t at = kRecorderOff;
    const uint8_t rexByte[6] = {0x48, 0x48, 0x48, 0x48, 0x4C, 0x4C};   // mov [rip+d], r8/r9 need REX.R
    const uint8_t opReg[6] = {0x3D, 0x35, 0x15, 0x0D, 0x05, 0x0D};  // mov [rip+d], rdi/rsi/rdx/rcx/r8/r9
    for (int i = 0; i < 6; ++i) {
      g_arena[at] = rexByte[i]; g_arena[at + 1] = 0x89; g_arena[at + 2] = opReg[i];
      putRel32(at + 3, at + 7, kTextSaveOff + uint32_t(i) * 8);
      at += 7;
    }
    g_arena[at] = 0x48; g_arena[at + 1] = 0xFF; g_arena[at + 2] = 0x05;  // inc [rip+d]
    putRel32(at + 3, at + 7, kTextSaveOff + 0x30);
    at += 7;
    g_arena[at] = 0xB8;  // mov eax, sentinel
    const uint32_t s = uint32_t(kStockSentinel);
    std::memcpy(g_arena + at + 1, &s, 4);
    at += 5;
    g_arena[at] = 0xC3;
  }
  putIndirectStub(kForeignTextStubOff, reinterpret_cast<const void*>(&foreignTextLookup));
  putIndirectStub(kForeignTabStubOff, reinterpret_cast<const void*>(&foreignTabEnum));
  putIndirectStub(kStockTabStubOff, reinterpret_cast<const void*>(&stockTabEnum));
  putIndirectStub(kThirdTabStubOff, reinterpret_cast<const void*>(&thirdTabEnum));
  // text_lookup entry
  if (!foreign) {
    const uint8_t head[] = {0x55, 0x48, 0x89, 0xE5, 0x41, 0x57, 0x41, 0x5F, 0x5D};  // prologue, pop r15, pop rbp
    std::memcpy(g_arena + kTextLookupOff, head, sizeof head);
    putCallOrJmp(kTextLookupOff + 9, 0xE9, kRecorderOff);
  } else {
    putCallOrJmp(kTextLookupOff, 0xE9, kForeignTextStubOff);
    g_arena[kTextLookupOff + 5] = g_arena[kTextLookupOff + 6] = g_arena[kTextLookupOff + 7] = 0x90;
  }
  // tab_populate call site: align rsp before the E8 call site (just like a real function frame),
  // then E8 rel32 + three pad bytes at kTabPopulateOff, then add rsp,8 + ret after the patched 8.
  const uint8_t sub8[] = {0x48, 0x83, 0xEC, 0x08};
  const uint8_t add8ret[] = {0x48, 0x83, 0xC4, 0x08, 0xC3};
  std::memcpy(g_arena + kTabPopulateOff - 4, sub8, sizeof sub8);
  putCallOrJmp(kTabPopulateOff, 0xE8, foreign ? kForeignTabStubOff : kStockTabStubOff);
  g_arena[kTabPopulateOff + 5] = g_arena[kTabPopulateOff + 6] = g_arena[kTabPopulateOff + 7] = 0x90;
  std::memcpy(g_arena + kTabPopulateOff + 8, add8ret, sizeof add8ret);
  std::memcpy(g_origText, g_arena + kTextLookupOff, 8);
  std::memcpy(g_origTab, g_arena + kTabPopulateOff, 8);
  // Row pool global + 48-byte header: base, stride 0x90, cap 128, used 21.
  put64(kPoolGlobalOff, va(kPoolHdrOff));
  put64(kPoolHdrOff, va(kBlockOff));
  put32(kPoolHdrOff + 8, 0x90);
  put32(kPoolHdrOff + 0xC, 128);
  put32(kPoolHdrOff + 0x10, 21);
  for (int i = 0; i < SR_ATTR_COUNT; ++i)
    put32(kAttrsOff + uint32_t(i) * 4, 0xA0000001u + uint32_t(i) * 0x1111u);
  // Live text vtable: [0]/[1] trap, [2] the real getString, [3..7] dummy.
  const uint64_t vt[8] = {uint64_t(reinterpret_cast<void*>(&trapDtor)),
                          uint64_t(reinterpret_cast<void*>(&trapDtor)),
                          uint64_t(reinterpret_cast<void*>(&fakeGetString)),
                          uint64_t(reinterpret_cast<void*>(&dummyFn)),
                          uint64_t(reinterpret_cast<void*>(&dummyFn)),
                          uint64_t(reinterpret_cast<void*>(&dummyFn)),
                          uint64_t(reinterpret_cast<void*>(&dummyFn)),
                          uint64_t(reinterpret_cast<void*>(&dummyFn))};
  std::memcpy(g_arena + kLiveTextVtableOff, vt, sizeof vt);
  resetCounters();
}

sr::SettingsAddrs makeAddrs() {
  sr::SettingsAddrs a;
  a.textLookup = va(kTextLookupOff);
  a.tabHashOff = 0x22C;
  a.tabPopulate = va(kTabPopulateOff);
  a.tabEnumFn = va(kStockTabStubOff);
  a.addRow = uint64_t(reinterpret_cast<void*>(&fakeAddRow));
  a.rowPool = va(kPoolGlobalOff);
  a.commitRet = va(kCommitRetOff);
  a.rowVtable = va(kRowVtableOff);
  a.textObjectVtable = va(kLiveTextVtableOff);
  for (int i = 0; i < SR_ATTR_COUNT; ++i) a.attrGlobals[i] = va(kAttrsOff + uint32_t(i) * 4);
  return a;
}
sr::SettingsValues initialValues() {
  sr::SettingsValues v;
  v.volume = 80; v.boostDb = 3; v.musicBoostDb = -2; v.airplayBoostDb = 5;
  v.spotifyInput = true; v.localInput = true; v.dlnaInput = false; v.airplayInput = false;
  v.wheelIcon = true; v.wheelHint = 2; v.liveLabel = 2; v.coverSource = 1;
  return v;
}
sr::SettingsMenuOptions makeOpts() {
  sr::SettingsMenuOptions o;
  o.hasOnlineCovers = true;
  o.captureUnmatched = true;
  return o;
}
SettingsShared* sharedState() {
  return reinterpret_cast<SettingsShared*>(g_arena + kBlockOff + SR_OFF_SETTINGS_DATA);
}
void setMgrHash(uint32_t h) { put32(kMgrOff + 0x22C, h); }
uint64_t textSave(int i) { uint64_t v = 0; std::memcpy(&v, g_arena + kTextSaveOff + size_t(i) * 8, 8); return v; }
const char* kTitles[12] = {"Radio Volume", "Spotify Gain (dB)", "Local Music Gain (dB)", "AirPlay Gain (dB)", "Spotify Input",
                           "Local Music Input", "DLNA Input", "AirPlay Input", "Online Covers", "Wheel Album Art",
                           "Wheel Button Hint", "Live Label Mode"};
const char* kDescs[12] = {"Radio volume (0 to 100)", "Gain for Spotify playback in decibels",
                          "Gain for local music playback in decibels",
                          "Gain for AirPlay playback in decibels",
                          "Enable Spotify via Soloist on Radio 305 (switch inputs on the radio wheel)",
                          "Enable local music folders on Radio 305 (switch inputs on the radio wheel)",
                          "Enable DLNA MediaRenderer casting on Radio 305 (default off)",
                          "Enable AirPlay 1 audio receiver input on the radio wheel",
                          "Online album art for local songs: 1=None, 2=Deezer, 3=MusicBrainz",
                          "Show album art on the radio wheel icon",
                          "Radio wheel button hints: 1=Off, 2=Minimal, 3=Auto, 4=Always",
                          "Update open radio wheel label live: 1=Off, 2=Watch, 3=Active"};
using TextFn = uint64_t (*)(uint64_t, uint64_t, uint64_t, uint64_t);
using QueryFn = const void* (*)(const void*, uint32_t);

void checkRow0Attrs() {
  CHECK(g_rows.size() == 12);
  if (g_rows.size() != 12) return;
  for (size_t i = 0; i < g_rows.size(); ++i) {
    const RecordedRow& r = g_rows[i];
    CHECK(r.shapeOk);
    CHECK(r.provider != nullptr);
    if (!r.provider) continue;
    const auto* d = static_cast<const SettingsRowDesc*>(r.provider);
    CHECK(d->titleHash == sr::SettingsMenu::joaat(kTitles[i]));
    CHECK(d->descHash == sr::SettingsMenu::joaat(kDescs[i]));
    CHECK(d->sortKey == uint32_t(i + 1));
    CHECK(r.title == d->titleHash && r.desc == d->descHash && r.sort == d->sortKey);
    CHECK(r.cat[0] == SR_SETTINGS_AUDIO_TAB_HASH && r.cat[1] == 0);
    CHECK(r.sec[0] == sr::SettingsMenu::joaat("Radio 305") && r.sec[1] == 100);
    CHECK(r.nosave != 0 && r.attrPtr[SR_ATTR_NOSAVE] != nullptr);
    CHECK(d->enabled == 1 && d->index == uint32_t(i));
  }
  // Types and ranges per row.
  const auto* d0 = static_cast<const SettingsRowDesc*>(g_rows[0].provider);
  CHECK(d0->memberType == SR_TYPE_UINT32 && g_rows[0].widgetKind == SR_WIDGET_SLIDER);
  CHECK(g_rows[0].uMin == 0 && g_rows[0].uMax == 100 && g_rows[0].uStep == 5);
  CHECK(g_rows[0].attrPtr[SR_ATTR_SMIN] == nullptr);
  const int gainRows[] = {1, 2, 3};
  for (int i : gainRows) {
    const auto* d = static_cast<const SettingsRowDesc*>(g_rows[size_t(i)].provider);
    CHECK(d->memberType == SR_TYPE_INT32 && g_rows[size_t(i)].widgetKind == SR_WIDGET_SLIDER);
    CHECK(g_rows[size_t(i)].sMin == -24 && g_rows[size_t(i)].sMax == 18 && g_rows[size_t(i)].sStep == 1);
    CHECK(g_rows[size_t(i)].attrPtr[SR_ATTR_UMIN] == nullptr);
  }
  const int boolRows[] = {4, 5, 6, 7, 9};
  for (int i : boolRows) {
    const auto* d = static_cast<const SettingsRowDesc*>(g_rows[size_t(i)].provider);
    CHECK(d->memberType == SR_TYPE_BOOL && g_rows[size_t(i)].widgetKind == SR_WIDGET_TOGGLE);
    CHECK(g_rows[size_t(i)].attrPtr[SR_ATTR_UMIN] == nullptr && g_rows[size_t(i)].attrPtr[SR_ATTR_SMIN] == nullptr);
  }
  const int stepperRows[] = {8, 11};
  for (int i : stepperRows) {
    const auto* d = static_cast<const SettingsRowDesc*>(g_rows[size_t(i)].provider);
    CHECK(d->memberType == SR_TYPE_UINT32 && g_rows[size_t(i)].widgetKind == SR_WIDGET_STEPPER);
    CHECK(g_rows[size_t(i)].uMin == 0 && g_rows[size_t(i)].uMax == 2 && g_rows[size_t(i)].uStep == 1);
    CHECK(g_rows[size_t(i)].attrPtr[SR_ATTR_SMIN] == nullptr);
  }
  CHECK(g_rows[8].widgetAux == sr::SettingsMenu::joaat("R305_COVERS"));
  CHECK(g_rows[11].widgetAux == sr::SettingsMenu::joaat("R305_LIVELABEL"));
  // Wheel Button Hint: a 0..3 stepper (Off/Minimal/Auto/Always), not a toggle.
  {
    const auto* d = static_cast<const SettingsRowDesc*>(g_rows[10].provider);
    CHECK(d->memberType == SR_TYPE_UINT32 && g_rows[10].widgetKind == SR_WIDGET_STEPPER);
    CHECK(g_rows[10].uMin == 0 && g_rows[10].uMax == 3 && g_rows[10].uStep == 1);
    CHECK(g_rows[10].attrPtr[SR_ATTR_SMIN] == nullptr);
    CHECK(g_rows[10].widgetAux == sr::SettingsMenu::joaat("R305_WHEELHINT"));
  }
}
void populate(uint64_t tabVa, uint32_t tabHash, void* enumSource, void* enumDesc) {
  setMgrHash(tabHash);
  const uint64_t entry = (tabVa == va(kTabPopulateOff)) ? (tabVa - 4) : tabVa;
  settings_test_call_tab_populate(reinterpret_cast<void*>(entry), enumSource, enumDesc,
                                  reinterpret_cast<void*>(va(kMgrOff)));
}
void populate4(uint64_t tabVa, uint32_t tabHash, void* enumSource, void* enumDesc, uint64_t arg3, uint64_t arg4) {
  setMgrHash(tabHash);
  const uint64_t entry = (tabVa == va(kTabPopulateOff)) ? (tabVa - 4) : tabVa;
  settings_test_call_tab_populate4(reinterpret_cast<void*>(entry), enumSource, enumDesc,
                                   reinterpret_cast<void*>(va(kMgrOff)), arg3, arg4);
}

void testRegisterPreservation() {
  setupArena(false);
  LocalMemory local;
  sr::SettingsMenu menu(local, va(kBlockOff), makeAddrs(), initialValues(), makeOpts());
  CHECK(menu.install(false) && menu.status() == sr::SettingsMenu::Status::Active);
  static uint8_t enumSourceBuf[16] = {};
  void* enumSource = enumSourceBuf;
  static FakeClosureChain chain;
  const uint64_t mgrVa = va(kMgrOff);
  constexpr uint64_t kArg3 = 0x1122334455667788ULL;
  constexpr uint64_t kArg4 = 0x8877665544332211ULL;
  // Graphics tab is pure pass-through: all four SysV args must reach the stock
  // enum step intact and no rows are added. The non-audio tab hash in the
  // manager also proves r12=settingsMgr reached the stub, as it selects the tab.
  resetCounters();
  chain.init(0x7A62CA2D, mgrVa, fakeAddRowVa());
  populate4(va(kTabPopulateOff), 0x7A62CA2D, enumSource, &chain.head, kArg3, kArg4);
  CHECK(g_stockTabCalls == 1 && g_stockTabAdder == enumSource && g_stockTabEnum == &chain.head &&
        g_stockTabArg3 == kArg3 && g_stockTabArg4 == kArg4);
  CHECK(g_rows.empty());
  CHECK(g_lastAddRowCtx == nullptr);
  // Audio tab: same four-arg forwarding, plus our rows (again via r12).
  resetCounters();
  chain.init(SR_SETTINGS_AUDIO_TAB_HASH, mgrVa, fakeAddRowVa());
  populate4(va(kTabPopulateOff), SR_SETTINGS_AUDIO_TAB_HASH, enumSource, &chain.head, kArg3, kArg4);
  CHECK(g_stockTabCalls == 1 && g_stockTabAdder == enumSource && g_stockTabEnum == &chain.head &&
        g_stockTabArg3 == kArg3 && g_stockTabArg4 == kArg4);
  CHECK(g_rows.size() == 12);
  CHECK(g_lastAddRowCtx == static_cast<void*>(&chain.adderCtx));
  CHECK(g_lastAddRowCtx != enumSource);
  // text_lookup miss: all six SysV arg registers must survive the stub and the
  // trampoline tail-jump to stock text_lookup (recorded by the arena recorder).
  constexpr uint64_t kA1 = 0x0102030405060708ULL;
  constexpr uint64_t kA2 = 0xDEADBEEFULL;
  constexpr uint64_t kA3 = 0x1122334455667788ULL;
  constexpr uint64_t kA4 = 0x8877665544332211ULL;
  constexpr uint64_t kA5 = 0xA8B7C6D5E4F31230ULL;
  constexpr uint64_t kA6 = 0x30415263748596A7ULL;
  CHECK(settings_test_call_text6(reinterpret_cast<void*>(va(kTextLookupOff)), kA1, kA2, kA3, kA4, kA5,
                                 kA6) == kStockSentinel);
  CHECK(textSave(0) == kA1 && textSave(1) == kA2 && textSave(2) == kA3 && textSave(3) == kA4 &&
        textSave(4) == kA5 && textSave(5) == kA6);
  CHECK(textSave(6) == 1);
  menu.remove(false);
}

void testReuseReattach() {
  // Payload restart reusing live hooks and block: the first instance is
  // deliberately not removed before the second install.
  {
    setupArena(false);
    LocalMemory local;
    sr::SettingsMenu first(local, va(kBlockOff), makeAddrs(), initialValues(), makeOpts());
    CHECK(first.install(false) && first.status() == sr::SettingsMenu::Status::Active);
    uint8_t trampBefore[32] = {};
    std::memcpy(trampBefore, sharedState()->trampoline, sizeof trampBefore);
    const uint64_t origTextBefore = sharedState()->origTextLookupFn;
    const uint64_t origTabBefore = sharedState()->origTabEnumFn;
    uint8_t textEntryBefore[8] = {}, tabEntryBefore[8] = {};
    std::memcpy(textEntryBefore, g_arena + kTextLookupOff, sizeof textEntryBefore);
    std::memcpy(tabEntryBefore, g_arena + kTabPopulateOff, sizeof tabEntryBefore);
    sr::SettingsMenu second(local, va(kBlockOff), makeAddrs(), initialValues(), makeOpts());
    CHECK(second.install(false) && second.status() == sr::SettingsMenu::Status::Active);
    // reusedTab_/reusedText_ have no public accessor; reuse is observable as
    // Active with neither entry chained, the saved stock targets and the
    // trampoline untouched, and the existing patch bytes still in place.
    CHECK(!second.chainedTabPopulate() && !second.chainedTextLookup());
    CHECK(sharedState()->origTextLookupFn == origTextBefore && sharedState()->origTabEnumFn == origTabBefore);
    CHECK(origTextBefore == va(kBlockOff) + SR_OFF_SETTINGS_DATA + offsetof(SettingsShared, trampoline));
    CHECK(std::memcmp(sharedState()->trampoline, trampBefore, sizeof trampBefore) == 0);
    CHECK(std::memcmp(g_arena + kTextLookupOff, textEntryBefore, sizeof textEntryBefore) == 0);
    CHECK(std::memcmp(g_arena + kTabPopulateOff, tabEntryBefore, sizeof tabEntryBefore) == 0);
    CHECK(sharedState()->enabled == 1);
    static uint8_t enumSourceBuf[16] = {};
    void* enumSource = enumSourceBuf;
    static FakeClosureChain chain;
    resetCounters();
    chain.init(SR_SETTINGS_AUDIO_TAB_HASH, va(kMgrOff), fakeAddRowVa());
    populate(va(kTabPopulateOff), SR_SETTINGS_AUDIO_TAB_HASH, enumSource, &chain.head);
    CHECK(g_stockTabCalls == 1 && g_stockTabAdder == enumSource && g_stockTabEnum == &chain.head);
    CHECK(g_rows.size() == 12);
    CHECK(g_lastAddRowCtx == static_cast<void*>(&chain.adderCtx));
    CHECK(g_lastAddRowCtx != enumSource);
    const auto textCall = reinterpret_cast<TextFn>(reinterpret_cast<void*>(va(kTextLookupOff)));
    const uint64_t objVa = textCall(0xAAAA, sr::SettingsMenu::joaat(kTitles[0]), 0xBBBB, 0xCCCC);
    CHECK(objVa != 0);
    if (objVa != 0) {
      auto* obj = reinterpret_cast<uint64_t*>(objVa);
      const char* str = reinterpret_cast<const char*>(obj[1]);
      CHECK(str != nullptr && std::strcmp(str, kTitles[0]) == 0);
    }
    CHECK(textCall(0x1111, 0xDEADBEEF, 0x3333, 0x4444) == kStockSentinel);
    // Deliberately no remove() on either instance, as after a payload exit.
  }
  // Mutated stub bytes must refuse reuse and leave the stub disabled.
  {
    setupArena(false);
    LocalMemory local;
    sr::SettingsMenu first(local, va(kBlockOff), makeAddrs(), initialValues(), makeOpts());
    CHECK(first.install(false) && first.status() == sr::SettingsMenu::Status::Active);
    g_arena[kBlockOff + SR_OFF_SETTINGS_CODE] ^= 0xFF;
    sr::SettingsMenu second(local, va(kBlockOff), makeAddrs(), initialValues(), makeOpts());
    CHECK(!second.install(false) && second.status() == sr::SettingsMenu::Status::Refused);
    CHECK(sharedState()->enabled == 0);
  }
  // Write failure while disabling a reused, still-active stub must refuse
  // before the text table, shared state, stub or hook entries are touched.
  {
    setupArena(false);
    LocalMemory local;
    const uint64_t blockVa = va(kBlockOff);
    sr::SettingsMenu first(local, blockVa, makeAddrs(), initialValues(), makeOpts());
    CHECK(first.install(false) && first.status() == sr::SettingsMenu::Status::Active);
    CHECK(sharedState()->enabled == 1);
    const uint64_t enabledVa = blockVa + SR_OFF_SETTINGS_DATA + offsetof(SettingsShared, enabled);
    static uint8_t sharedBefore[sizeof(SettingsShared)] = {};
    static uint8_t textBefore[sizeof(SettingsTextTable)] = {};
    static uint8_t stubBefore[sizeof(kSettingsStub)] = {};
    std::memcpy(sharedBefore, sharedState(), sizeof sharedBefore);
    std::memcpy(textBefore, g_arena + kBlockOff + SR_OFF_SETTINGS_TEXT, sizeof textBefore);
    std::memcpy(stubBefore, g_arena + kBlockOff + SR_OFF_SETTINGS_CODE, sizeof stubBefore);
    uint8_t textEntryBefore[8] = {}, tabEntryBefore[8] = {};
    std::memcpy(textEntryBefore, g_arena + kTextLookupOff, sizeof textEntryBefore);
    std::memcpy(tabEntryBefore, g_arena + kTabPopulateOff, sizeof tabEntryBefore);
    local.failNextWriteTo(enabledVa);
    sr::SettingsMenu second(local, blockVa, makeAddrs(), initialValues(), makeOpts());
    CHECK(!second.install(false) && second.status() == sr::SettingsMenu::Status::Refused);
    CHECK(sharedState()->enabled == 1);
    CHECK(std::memcmp(sharedState(), sharedBefore, sizeof sharedBefore) == 0);
    CHECK(std::memcmp(g_arena + kBlockOff + SR_OFF_SETTINGS_TEXT, textBefore, sizeof textBefore) == 0);
    CHECK(std::memcmp(g_arena + kBlockOff + SR_OFF_SETTINGS_CODE, stubBefore, sizeof stubBefore) == 0);
    CHECK(std::memcmp(g_arena + kTextLookupOff, textEntryBefore, sizeof textEntryBefore) == 0);
    CHECK(std::memcmp(g_arena + kTabPopulateOff, tabEntryBefore, sizeof tabEntryBefore) == 0);
    local.clearFail();
  }
}

void testChangedMaskIsolation() {
  // Only Volume changes in the game values.
  {
    setupArena(false);
    LocalMemory local;
    sr::SettingsMenu menu(local, va(kBlockOff), makeAddrs(), initialValues(), makeOpts());
    CHECK(menu.install(false) && menu.status() == sr::SettingsMenu::Status::Active);
    sharedState()->audioCalls = 1;  // step() only accepts game edits after Audio populate.
    sr::SettingsValues live = initialValues();
    sr::SettingsValues out = live;
    sharedState()->values[0] = 42;
    uint32_t mask = 0xFFFFFFFFu;
    CHECK(menu.step(300.0, live, out, &mask));
    CHECK(mask == sr::SettingsMenu::kChangedVolume);
    CHECK(out.volume == 42);
    CHECK(out.boostDb == live.boostDb && out.musicBoostDb == live.musicBoostDb && out.airplayBoostDb == live.airplayBoostDb &&
          out.spotifyInput == live.spotifyInput && out.localInput == live.localInput &&
          out.dlnaInput == live.dlnaInput && out.airplayInput == live.airplayInput &&
          out.wheelIcon == live.wheelIcon && out.wheelHint == live.wheelHint &&
          out.liveLabel == live.liveLabel && out.coverSource == live.coverSource);
    menu.remove(false);
  }
  // Separately, only DLNA Input changes in the game values.
  {
    setupArena(false);
    LocalMemory local;
    sr::SettingsMenu menu(local, va(kBlockOff), makeAddrs(), initialValues(), makeOpts());
    CHECK(menu.install(false) && menu.status() == sr::SettingsMenu::Status::Active);
    sharedState()->audioCalls = 1;  // step() only accepts game edits after Audio populate.
    sr::SettingsValues live = initialValues();
    sr::SettingsValues out = live;
    sharedState()->values[6] = 1;
    uint32_t mask = 0xFFFFFFFFu;
    CHECK(menu.step(400.0, live, out, &mask));
    CHECK(mask == sr::SettingsMenu::kChangedDlnaInput);
    CHECK(out.dlnaInput == true);
    CHECK(out.volume == live.volume && out.boostDb == live.boostDb && out.musicBoostDb == live.musicBoostDb && out.airplayBoostDb == live.airplayBoostDb &&
          out.spotifyInput == live.spotifyInput && out.localInput == live.localInput &&
          out.airplayInput == live.airplayInput && out.wheelIcon == live.wheelIcon && out.wheelHint == live.wheelHint &&
          out.liveLabel == live.liveLabel && out.coverSource == live.coverSource);
    menu.remove(false);
  }
  // Separately, only AirPlay Input changes in the game values.
  {
    setupArena(false);
    LocalMemory local;
    sr::SettingsMenu menu(local, va(kBlockOff), makeAddrs(), initialValues(), makeOpts());
    CHECK(menu.install(false) && menu.status() == sr::SettingsMenu::Status::Active);
    sharedState()->audioCalls = 1;  // step() only accepts game edits after Audio populate.
    sr::SettingsValues live = initialValues();
    sr::SettingsValues out = live;
    sharedState()->values[7] = 1;
    uint32_t mask = 0xFFFFFFFFu;
    CHECK(menu.step(425.0, live, out, &mask));
    CHECK(mask == sr::SettingsMenu::kChangedAirPlayInput);
    CHECK(out.airplayInput == true);
    CHECK(out.volume == live.volume && out.boostDb == live.boostDb && out.musicBoostDb == live.musicBoostDb && out.airplayBoostDb == live.airplayBoostDb &&
          out.spotifyInput == live.spotifyInput && out.localInput == live.localInput &&
          out.dlnaInput == live.dlnaInput && out.wheelIcon == live.wheelIcon && out.wheelHint == live.wheelHint &&
          out.liveLabel == live.liveLabel && out.coverSource == live.coverSource);
    menu.remove(false);
  }
  // Separately, only CoverSource changes in the game values.
  {
    setupArena(false);
    LocalMemory local;
    sr::SettingsMenu menu(local, va(kBlockOff), makeAddrs(), initialValues(), makeOpts());
    CHECK(menu.install(false) && menu.status() == sr::SettingsMenu::Status::Active);
    sharedState()->audioCalls = 1;  // step() only accepts game edits after Audio populate.
    sr::SettingsValues live = initialValues();
    sr::SettingsValues out = live;
    sharedState()->values[8] = 2;
    uint32_t mask = 0xFFFFFFFFu;
    CHECK(menu.step(450.0, live, out, &mask));
    CHECK(mask == sr::SettingsMenu::kChangedCoverSource);
    CHECK(out.coverSource == 2);
    CHECK(out.volume == live.volume && out.boostDb == live.boostDb && out.musicBoostDb == live.musicBoostDb && out.airplayBoostDb == live.airplayBoostDb &&
          out.spotifyInput == live.spotifyInput && out.localInput == live.localInput &&
          out.dlnaInput == live.dlnaInput && out.airplayInput == live.airplayInput &&
          out.wheelIcon == live.wheelIcon && out.wheelHint == live.wheelHint &&
          out.liveLabel == live.liveLabel);
    menu.remove(false);
  }
}

// The AirPlay Gain (dB) slider on row 3: an in-range game edit reads back as is and sets only its
// own mask bit; out-of-range edits clamp to [-24, 18] and the clamp is written back to the game;
// a host value is written to the game and not reported; the row's bounds are -24..18 step 1.
void testAirPlayGainSlider() {
  setupArena(false);
  LocalMemory local;
  sr::SettingsMenu menu(local, va(kBlockOff), makeAddrs(), initialValues(), makeOpts());
  CHECK(menu.install(false) && menu.status() == sr::SettingsMenu::Status::Active);
  CHECK(sr::SettingsMenu::kChangedAirPlayBoostDb == (1u << 11));
  CHECK(sharedState()->values[3] == 5);  // installed from the initial value
  CHECK(sharedState()->rows[3].sMin == -24 && sharedState()->rows[3].sMax == 18 && sharedState()->rows[3].sStep == 1);
  sharedState()->audioCalls = 1;  // step() only accepts game edits after Audio populate.
  int32_t* vals = sharedState()->values;
  sr::SettingsValues live = initialValues();
  sr::SettingsValues out = live;
  uint32_t mask = 0;
  auto unchangedExceptAirPlayGain = [&]() {
    return out.volume == live.volume && out.boostDb == live.boostDb && out.musicBoostDb == live.musicBoostDb &&
           out.spotifyInput == live.spotifyInput && out.localInput == live.localInput &&
           out.dlnaInput == live.dlnaInput && out.airplayInput == live.airplayInput &&
           out.wheelIcon == live.wheelIcon && out.wheelHint == live.wheelHint && out.liveLabel == live.liveLabel &&
           out.coverSource == live.coverSource;
  };
  // In range: -12 reads back as is, only this row's bit is set, the others are untouched.
  const int32_t neg = -12;
  std::memcpy(&vals[3], &neg, 4);
  out = live;
  CHECK(menu.step(700.0, live, out, &mask));
  CHECK(mask == sr::SettingsMenu::kChangedAirPlayBoostDb && out.airplayBoostDb == -12 && unchangedExceptAirPlayGain());
  live.airplayBoostDb = -12;  // what the settings handler stores
  // Above the range: 999 clamps to 18 and the clamp is written back to the game.
  const int32_t big = 999;
  std::memcpy(&vals[3], &big, 4);
  out = live;
  mask = 0;
  CHECK(menu.step(701.0, live, out, &mask));
  CHECK(mask == sr::SettingsMenu::kChangedAirPlayBoostDb && out.airplayBoostDb == 18 && vals[3] == 18);
  live.airplayBoostDb = 18;
  // Below the range: -999 clamps to -24.
  const int32_t small = -999;
  std::memcpy(&vals[3], &small, 4);
  out = live;
  mask = 0;
  CHECK(menu.step(702.0, live, out, &mask));
  CHECK(mask == sr::SettingsMenu::kChangedAirPlayBoostDb && out.airplayBoostDb == -24 && vals[3] == -24);
  live.airplayBoostDb = -24;
  // Host-side change (from the Spotify or the wheel side): written to the game, not reported.
  live.airplayBoostDb = 9;
  out = live;
  mask = 0xFFFFFFFFu;
  CHECK(!menu.step(703.0, live, out, &mask) && mask == 0);
  CHECK(vals[3] == 9 && out.airplayBoostDb == 9);
  // The host value is now the game's: a later poll with nothing new changes nothing.
  out = live;
  mask = 0xFFFFFFFFu;
  CHECK(!menu.step(704.0, live, out, &mask) && mask == 0 && vals[3] == 9);
  menu.remove(false);
}

// Without online covers the Audio tab has 11 rows: the AirPlay gain is still the fourth one.
void testNoCoversRowCount() {
  setupArena(false);
  LocalMemory local;
  sr::SettingsMenuOptions opts = makeOpts();
  opts.hasOnlineCovers = false;
  sr::SettingsMenu menu(local, va(kBlockOff), makeAddrs(), initialValues(), opts);
  CHECK(menu.install(false) && menu.status() == sr::SettingsMenu::Status::Active);
  CHECK(sharedState()->rowCount == 11);
  static uint8_t enumSourceBuf[16] = {};
  void* enumSource = enumSourceBuf;
  static FakeClosureChain chain;
  resetCounters();
  chain.init(SR_SETTINGS_AUDIO_TAB_HASH, va(kMgrOff), fakeAddRowVa());
  populate(va(kTabPopulateOff), SR_SETTINGS_AUDIO_TAB_HASH, enumSource, &chain.head);
  CHECK(g_rows.size() == 11);
  if (g_rows.size() == 11) {
    CHECK(g_rows[3].title == sr::SettingsMenu::joaat("AirPlay Gain (dB)"));
    CHECK(g_rows[3].sMin == -24 && g_rows[3].sMax == 18 && g_rows[3].sStep == 1);
    for (const RecordedRow& r : g_rows) CHECK(r.title != sr::SettingsMenu::joaat("Online Covers"));
  }
  menu.remove(false);
}

void testTeardownZeroGuard() {
  setupArena(false);
  LocalMemory local;
  sr::SettingsMenu menu(local, va(kBlockOff), makeAddrs(), initialValues(), makeOpts());
  CHECK(menu.install(false) && menu.status() == sr::SettingsMenu::Status::Active);
  CHECK(sharedState()->audioCalls == 0);
  const sr::SettingsValues live = initialValues();
  sr::SettingsValues out{};
  auto resetOut = [&]() {
    out.volume = 7;
    out.boostDb = -7;
    out.musicBoostDb = 9;
    out.spotifyInput = false;
    out.localInput = false;
    out.dlnaInput = true;
    out.airplayInput = true;
    out.wheelIcon = true;
    out.wheelHint = 3;
    out.liveLabel = 1;
    out.coverSource = 1;
    out.airplayBoostDb = 11;
  };
  auto outUntouched = [&]() {
    return out.volume == 7 && out.boostDb == -7 && out.musicBoostDb == 9 && !out.spotifyInput && !out.localInput &&
           out.dlnaInput && out.airplayInput && out.wheelIcon && out.wheelHint == 3 && out.liveLabel == 1 &&
           out.coverSource == 1 && out.airplayBoostDb == 11;
  };
  // Before Audio populate (audioCalls == 0): zeroed values must not look like user edits.
  std::memset(sharedState()->values, 0, sizeof sharedState()->values);
  resetOut();
  uint32_t mask = 0xFFFFFFFFu;
  CHECK(!menu.step(500.0, live, out, &mask));
  CHECK(mask == 0);
  CHECK(outUntouched());
  // After Audio populate, game shutdown zeroing the whole shared state (header included)
  // must be ignored: step() returns false with mask still 0 and outChanged untouched.
  sharedState()->audioCalls = 1;
  std::memset(sharedState(), 0, sizeof(*sharedState()));
  CHECK(sharedState()->magic == 0 && sharedState()->enabled == 0);
  resetOut();
  mask = 0;
  CHECK(!menu.step(501.0, live, out, &mask));
  CHECK(mask == 0);
  CHECK(outUntouched());
  menu.remove(false);
}

void testUnmatchedCapture() {
  // The stub records missed text hashes into unmatchedRing only after the
  // Audio tab has populated (audioCalls > 0), and stops at 16 entries.
  {
    setupArena(false);
    LocalMemory local;
    sr::SettingsMenu menu(local, va(kBlockOff), makeAddrs(), initialValues(), makeOpts());
    CHECK(menu.install(false) && menu.status() == sr::SettingsMenu::Status::Active);
    CHECK(sharedState()->captureUnmatched == 1);
    CHECK(sharedState()->audioCalls == 0 && sharedState()->unmatchedIdx == 0);
    const auto textCall = reinterpret_cast<TextFn>(reinterpret_cast<void*>(va(kTextLookupOff)));
    CHECK(textCall(0x1111, 0xD00D0001u, 0x3333, 0x4444) == kStockSentinel);
    CHECK(sharedState()->unmatchedIdx == 0);
    static uint8_t enumSourceBuf[16] = {};
    void* enumSource = enumSourceBuf;
    static FakeClosureChain chain;
    resetCounters();
    chain.init(SR_SETTINGS_AUDIO_TAB_HASH, va(kMgrOff), fakeAddRowVa());
    populate(va(kTabPopulateOff), SR_SETTINGS_AUDIO_TAB_HASH, enumSource, &chain.head);
    CHECK(g_rows.size() == 12);
    CHECK(sharedState()->audioCalls == 1 && sharedState()->unmatchedIdx == 0);
    CHECK(textCall(0x1111, 0xD00D1001u, 0x3333, 0x4444) == kStockSentinel);
    CHECK(sharedState()->unmatchedIdx == 1 && sharedState()->unmatchedRing[0] == 0xD00D1001u);
    for (uint32_t i = 0; i < 20; ++i)
      CHECK(textCall(0x1111, 0xD00D2000u + i, 0x3333, 0x4444) == kStockSentinel);
    CHECK(sharedState()->unmatchedIdx == 16);
    CHECK(sharedState()->unmatchedRing[15] == 0xD00D2000u + 14u);
    menu.remove(false);
  }
  // With captureUnmatched off, nothing is recorded even after Audio populate.
  {
    setupArena(false);
    LocalMemory local;
    sr::SettingsMenuOptions opts = makeOpts();
    opts.captureUnmatched = false;
    sr::SettingsMenu menu(local, va(kBlockOff), makeAddrs(), initialValues(), opts);
    CHECK(menu.install(false) && menu.status() == sr::SettingsMenu::Status::Active);
    CHECK(sharedState()->captureUnmatched == 0);
    static uint8_t enumSourceBuf[16] = {};
    void* enumSource = enumSourceBuf;
    static FakeClosureChain chain;
    resetCounters();
    chain.init(SR_SETTINGS_AUDIO_TAB_HASH, va(kMgrOff), fakeAddRowVa());
    populate(va(kTabPopulateOff), SR_SETTINGS_AUDIO_TAB_HASH, enumSource, &chain.head);
    CHECK(sharedState()->audioCalls == 1);
    const auto textCall = reinterpret_cast<TextFn>(reinterpret_cast<void*>(va(kTextLookupOff)));
    CHECK(textCall(0x1111, 0xD00D3001u, 0x3333, 0x4444) == kStockSentinel);
    CHECK(sharedState()->unmatchedIdx == 0);
    menu.remove(false);
  }
}

void testPatchAndEnableRollbacks() {
  // Write failure on the text_lookup patch: tab_populate is never patched.
  {
    setupArena(false);
    LocalMemory local;
    sr::SettingsMenu menu(local, va(kBlockOff), makeAddrs(), initialValues(), makeOpts());
    local.failNextWriteTo(va(kTextLookupOff));
    CHECK(!menu.install(false) && menu.status() == sr::SettingsMenu::Status::Refused);
    CHECK(std::memcmp(g_arena + kTabPopulateOff, g_origTab, 8) == 0);
    CHECK(std::memcmp(g_arena + kTextLookupOff, g_origText, 8) == 0);
    local.clearFail();
  }
  // Write failure on the final enabled=1 write, after both hooks are patched:
  // both entries must be rolled back to the stock bytes.
  {
    setupArena(false);
    LocalMemory local;
    sr::SettingsMenu menu(local, va(kBlockOff), makeAddrs(), initialValues(), makeOpts());
    const uint64_t enabledVa =
        va(kBlockOff + SR_OFF_SETTINGS_DATA) + offsetof(SettingsShared, enabled);
    local.failNextWriteTo(enabledVa);
    CHECK(!menu.install(false) && menu.status() == sr::SettingsMenu::Status::Refused);
    CHECK(std::memcmp(g_arena + kTabPopulateOff, g_origTab, 8) == 0);
    CHECK(std::memcmp(g_arena + kTextLookupOff, g_origText, 8) == 0);
    CHECK(sharedState()->enabled == 0);
    local.clearFail();
  }
  // enabled=1 write succeeds but its readback fails: the stub must be
  // re-disabled and both hooks rolled back to the stock bytes.
  {
    setupArena(false);
    LocalMemory local;
    sr::SettingsMenu menu(local, va(kBlockOff), makeAddrs(), initialValues(), makeOpts());
    const uint64_t enabledVa =
        va(kBlockOff + SR_OFF_SETTINGS_DATA) + offsetof(SettingsShared, enabled);
    local.failNextReadFrom(enabledVa);
    CHECK(!menu.install(false) && menu.status() == sr::SettingsMenu::Status::Refused);
    CHECK(sharedState()->enabled == 0);
    CHECK(std::memcmp(g_arena + kTabPopulateOff, g_origTab, 8) == 0);
    CHECK(std::memcmp(g_arena + kTextLookupOff, g_origText, 8) == 0);
    local.clearFail();
  }
}
void testClosureChainGuard() {
  setupArena(false);
  LocalMemory local;
  sr::SettingsMenu menu(local, va(kBlockOff), makeAddrs(), initialValues(), makeOpts());
  CHECK(menu.install(false) && menu.status() == sr::SettingsMenu::Status::Active);
  static uint8_t enumSourceBuf[16] = {};
  void* enumSource = enumSourceBuf;
  static FakeClosureChain chain;
  const uint64_t mgrVa = va(kMgrOff);
  const uint64_t addRowFnVa = fakeAddRowVa();
  // Valid chain: rows added with adderCtx resolved from enumDesc, not enumSource.
  resetCounters();
  chain.init(SR_SETTINGS_AUDIO_TAB_HASH, mgrVa, addRowFnVa);
  populate(va(kTabPopulateOff), SR_SETTINGS_AUDIO_TAB_HASH, enumSource, &chain.head);
  CHECK(g_stockTabCalls == 1 && g_stockTabAdder == enumSource && g_stockTabEnum == &chain.head);
  CHECK(g_rows.size() == 12);
  CHECK(g_lastAddRowCtx == static_cast<void*>(&chain.adderCtx) && g_lastAddRowCtx != enumSource);
  // Wrong invoke: skip fakeAddRow, still call stock, and do not call the wrong fn.
  resetCounters();
  chain.init(SR_SETTINGS_AUDIO_TAB_HASH, mgrVa, addRowFnVa);
  chain.leaf.invoke = uint64_t(reinterpret_cast<void*>(&trapDtor));
  populate(va(kTabPopulateOff), SR_SETTINGS_AUDIO_TAB_HASH, enumSource, &chain.head);
  CHECK(g_stockTabCalls == 1 && g_stockTabAdder == enumSource && g_stockTabEnum == &chain.head);
  CHECK(g_rows.empty() && g_lastAddRowCtx == nullptr && g_dtorCalled == 0);
  // Wrong tabHash in adderCtx: skip rows, still call stock.
  resetCounters();
  chain.init(SR_SETTINGS_AUDIO_TAB_HASH, mgrVa, addRowFnVa);
  chain.adderCtx.tabHash = 0x7A62CA2D;
  populate(va(kTabPopulateOff), SR_SETTINGS_AUDIO_TAB_HASH, enumSource, &chain.head);
  CHECK(g_stockTabCalls == 1 && g_stockTabAdder == enumSource && g_stockTabEnum == &chain.head);
  CHECK(g_rows.empty() && g_lastAddRowCtx == nullptr);
  // Wrong mgr in adderCtx: skip rows, still call stock.
  resetCounters();
  chain.init(SR_SETTINGS_AUDIO_TAB_HASH, mgrVa, addRowFnVa);
  chain.adderCtx.mgr = mgrVa + 0x1000;
  populate(va(kTabPopulateOff), SR_SETTINGS_AUDIO_TAB_HASH, enumSource, &chain.head);
  CHECK(g_stockTabCalls == 1 && g_stockTabAdder == enumSource && g_stockTabEnum == &chain.head);
  CHECK(g_rows.empty() && g_lastAddRowCtx == nullptr);
  menu.remove(false);
}
// A live block from an older build left WheelHint as BOOL/TOGGLE. Audio never populated
// (audioCalls == 0), so the reuse is allowed and rewrites the row as a UINT32 stepper.
void testReuseOldBoolWheelHintNoAudio() {
  setupArena(false);
  LocalMemory local;
  const uint64_t blockVa = va(kBlockOff);
  sr::SettingsMenu first(local, blockVa, makeAddrs(), initialValues(), makeOpts());
  CHECK(first.install(false) && first.status() == sr::SettingsMenu::Status::Active);
  SettingsShared* shared = sharedState();
  CHECK(shared->audioCalls == 0);
  shared->rows[10].memberType = SR_TYPE_BOOL;
  shared->rows[10].widget.kind = SR_WIDGET_TOGGLE;
  shared->wrappers[10][0x44] = SR_TYPE_BOOL;
  // Deliberately no remove() on the first instance, as after a payload exit.
  sr::SettingsMenu second(local, blockVa, makeAddrs(), initialValues(), makeOpts());
  CHECK(second.install(false) && second.status() == sr::SettingsMenu::Status::Active);
  CHECK(sharedState()->enabled == 1);
  CHECK(sharedState()->rows[10].memberType == SR_TYPE_UINT32);
  CHECK(sharedState()->rows[10].widget.kind == SR_WIDGET_STEPPER);
  CHECK(sharedState()->rows[10].uMin == 0 && sharedState()->rows[10].uMax == 3 &&
        sharedState()->rows[10].uStep == 1);
  CHECK(sharedState()->rows[10].widget.aux == sr::SettingsMenu::joaat("R305_WHEELHINT"));
  CHECK(sharedState()->wrappers[10][0x44] == SR_TYPE_UINT32);
  second.remove(false);
}

// The same old BOOL/TOGGLE row, but Audio already populated with it (audioCalls > 0): the
// cached widget would mismatch the new wrapper, so the reuse is refused and left disabled.
void testReuseOldBoolWheelHintAfterAudio() {
  setupArena(false);
  LocalMemory local;
  const uint64_t blockVa = va(kBlockOff);
  sr::SettingsMenu first(local, blockVa, makeAddrs(), initialValues(), makeOpts());
  CHECK(first.install(false) && first.status() == sr::SettingsMenu::Status::Active);
  SettingsShared* shared = sharedState();
  shared->rows[10].memberType = SR_TYPE_BOOL;
  shared->rows[10].widget.kind = SR_WIDGET_TOGGLE;
  shared->wrappers[10][0x44] = SR_TYPE_BOOL;
  shared->audioCalls = 1;
  sr::SettingsMenu second(local, blockVa, makeAddrs(), initialValues(), makeOpts());
  CHECK(!second.install(false) && second.status() == sr::SettingsMenu::Status::Refused);
  CHECK(sharedState()->enabled == 0);
  CHECK(std::strstr(second.lastError(), "incompatible row schema") != nullptr);
  // Refused reuse must not have rewritten the old row.
  CHECK(sharedState()->rows[10].memberType == SR_TYPE_BOOL);
}

// A clean remove() restores the stock hooks but leaves magic and audioCalls in the block. A fresh
// install after that takes the !reusing path, and must still be schema-guarded: the Audio tab
// already bound widgets to the old row types. The install is refused before any hook or row write.
void testReinstallAfterCleanRemoveSchemaDrift() {
  setupArena(false);
  LocalMemory local;
  const uint64_t blockVa = va(kBlockOff);
  sr::SettingsMenu first(local, blockVa, makeAddrs(), initialValues(), makeOpts());
  CHECK(first.install(false) && first.status() == sr::SettingsMenu::Status::Active);
  sharedState()->audioCalls = 1;
  first.remove(false);
  CHECK(first.status() == sr::SettingsMenu::Status::Removed);
  CHECK(sharedState()->magic == SR_SETTINGS_MAGIC && sharedState()->audioCalls == 1);
  CHECK(std::memcmp(g_arena + kTextLookupOff, g_origText, 8) == 0);
  CHECK(std::memcmp(g_arena + kTabPopulateOff, g_origTab, 8) == 0);
  // Schema drift: Wheel Button Hint back to the old BOOL/TOGGLE row.
  SettingsShared* shared = sharedState();
  shared->rows[10].memberType = SR_TYPE_BOOL;
  shared->rows[10].widget.kind = SR_WIDGET_TOGGLE;
  shared->wrappers[10][0x44] = SR_TYPE_BOOL;
  uint8_t rowBefore[sizeof(SettingsRowDesc)] = {};
  std::memcpy(rowBefore, &shared->rows[10], sizeof rowBefore);
  sr::SettingsMenu second(local, blockVa, makeAddrs(), initialValues(), makeOpts());
  CHECK(!second.install(false) && second.status() == sr::SettingsMenu::Status::Refused);
  CHECK(std::strstr(second.lastError(), "incompatible row schema") != nullptr);
  CHECK(std::memcmp(g_arena + kTextLookupOff, g_origText, 8) == 0);  // hooks not patched
  CHECK(std::memcmp(g_arena + kTabPopulateOff, g_origTab, 8) == 0);
  CHECK(sharedState()->enabled == 0);
  CHECK(std::memcmp(&sharedState()->rows[10], rowBefore, sizeof rowBefore) == 0);  // old row untouched
  CHECK(sharedState()->rows[10].memberType == SR_TYPE_BOOL && sharedState()->rows[10].widget.kind == SR_WIDGET_TOGGLE);
}

// Reuse of a live, Audio-populated block where Wheel Button Hint keeps its type and widget kind
// but drifts in its range (uMax 3 -> 2) or its widget aux. The reuse is refused and left disabled,
// and the drifted row is not rewritten.
void testReuseSameTypeBoundsOrAuxDrift() {
  for (int variant = 0; variant < 2; ++variant) {
    setupArena(false);
    LocalMemory local;
    const uint64_t blockVa = va(kBlockOff);
    sr::SettingsMenu first(local, blockVa, makeAddrs(), initialValues(), makeOpts());
    CHECK(first.install(false) && first.status() == sr::SettingsMenu::Status::Active);
    sharedState()->audioCalls = 1;
    SettingsShared* shared = sharedState();
    CHECK(shared->rows[10].memberType == SR_TYPE_UINT32 && shared->rows[10].widget.kind == SR_WIDGET_STEPPER);
    CHECK(shared->rows[10].uMax == 3);
    if (variant == 0)
      shared->rows[10].uMax = 2;
    else
      shared->rows[10].widget.aux = 0x0BADA0C5u;
    uint8_t rowBefore[sizeof(SettingsRowDesc)] = {};
    std::memcpy(rowBefore, &shared->rows[10], sizeof rowBefore);
    sr::SettingsMenu second(local, blockVa, makeAddrs(), initialValues(), makeOpts());
    CHECK(!second.install(false) && second.status() == sr::SettingsMenu::Status::Refused);
    CHECK(std::strstr(second.lastError(), "incompatible row schema") != nullptr);
    CHECK(sharedState()->enabled == 0);
    CHECK(std::memcmp(&sharedState()->rows[10], rowBefore, sizeof rowBefore) == 0);
  }
}

// A fresh install (!reusing, stock hooks) whose existing block cannot be read must fail closed:
// the schema guard cannot be evaluated, so nothing is written and the stock hooks stay in place.
void testFreshInstallUnreadableStateFailsClosed() {
  setupArena(false);
  LocalMemory local;
  const uint64_t blockVa = va(kBlockOff);
  local.failNextReadFrom(blockVa + SR_OFF_SETTINGS_DATA, 8);
  sr::SettingsMenu menu(local, blockVa, makeAddrs(), initialValues(), makeOpts());
  CHECK(!menu.install(false));
  CHECK(menu.status() == sr::SettingsMenu::Status::Refused);
  CHECK(std::strstr(menu.lastError(), "unreadable") != nullptr);
  CHECK(std::memcmp(g_arena + kTextLookupOff, g_origText, 8) == 0);
  CHECK(std::memcmp(g_arena + kTabPopulateOff, g_origTab, 8) == 0);
  CHECK(sharedState()->magic == 0 && sharedState()->enabled == 0);
  CHECK(g_arena[kBlockOff + SR_OFF_SETTINGS_CODE] == 0);  // stub never written
  local.clearFail();
}

// remove() keeps magic and audioCalls in the block. A compatible clean reinstall rewrites the block,
// so it must carry audioCalls over; otherwise a later clean remove() + incompatible reinstall would
// see audioCalls == 0 and skip the schema guard.
void testConsecutiveCleanReinstallPreservesAudioCalls() {
  setupArena(false);
  LocalMemory local;
  const uint64_t blockVa = va(kBlockOff);
  sr::SettingsMenu first(local, blockVa, makeAddrs(), initialValues(), makeOpts());
  CHECK(first.install(false) && first.status() == sr::SettingsMenu::Status::Active);
  sharedState()->audioCalls = 1;
  first.remove(false);
  CHECK(first.status() == sr::SettingsMenu::Status::Removed);

  // Compatible clean reinstall: succeeds and keeps the populated marker.
  sr::SettingsMenu second(local, blockVa, makeAddrs(), initialValues(), makeOpts());
  CHECK(second.install(false) && second.status() == sr::SettingsMenu::Status::Active);
  CHECK(sharedState()->audioCalls == 1);
  second.remove(false);
  CHECK(second.status() == sr::SettingsMenu::Status::Removed);

  // Drift row 10 back to BOOL/TOGGLE: the third clean reinstall must be refused by the guard.
  SettingsShared* shared = sharedState();
  shared->rows[10].memberType = SR_TYPE_BOOL;
  shared->rows[10].widget.kind = SR_WIDGET_TOGGLE;
  shared->wrappers[10][0x44] = SR_TYPE_BOOL;
  uint8_t rowBefore[sizeof(SettingsRowDesc)] = {};
  std::memcpy(rowBefore, &shared->rows[10], sizeof rowBefore);
  sr::SettingsMenu third(local, blockVa, makeAddrs(), initialValues(), makeOpts());
  CHECK(!third.install(false) && third.status() == sr::SettingsMenu::Status::Refused);
  CHECK(std::strstr(third.lastError(), "incompatible row schema") != nullptr);
  CHECK(std::memcmp(g_arena + kTextLookupOff, g_origText, 8) == 0);  // hooks stay stock
  CHECK(std::memcmp(g_arena + kTabPopulateOff, g_origTab, 8) == 0);
  CHECK(sharedState()->enabled == 0);
  CHECK(std::memcmp(&sharedState()->rows[10], rowBefore, sizeof rowBefore) == 0);
}

int runMain() {
  void* mem = mmap(nullptr, kArenaSize, PROT_READ | PROT_WRITE | PROT_EXEC, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
  if (mem == MAP_FAILED) { std::printf("SKIP: no RWX arena on this host\n"); return 0; }
  g_arena = static_cast<uint8_t*>(mem);
  assert(g_arena != nullptr);
  static uint8_t enumSourceBuf[16] = {};
  void* enumSource = enumSourceBuf;
  static FakeClosureChain chain;
  const uint64_t mgrVa = va(kMgrOff);
  const uint64_t blockVa = va(kBlockOff);
  const uint64_t ourTabVa = blockVa + SR_OFF_SETTINGS_CODE + kSettingsTabPopulateEntryOff;
  const uint64_t ourTextVa = blockVa + SR_OFF_SETTINGS_CODE + kSettingsTextLookupEntryOff;
  const auto textCall = reinterpret_cast<TextFn>(reinterpret_cast<void*>(va(kTextLookupOff)));
  LocalMemory local;

  // 1) Stock install + Audio/graphics populate, 2) NOSAVE, 3) text lookup, 4) step() sync.
  {
    setupArena(false);
    sr::SettingsMenu menu(local, blockVa, makeAddrs(), initialValues(), makeOpts());
    CHECK(menu.install(false) && menu.status() == sr::SettingsMenu::Status::Active);
    CHECK(!menu.chainedTabPopulate() && !menu.chainedTextLookup());
    resetCounters();
    chain.init(SR_SETTINGS_AUDIO_TAB_HASH, mgrVa, fakeAddRowVa());
    populate(va(kTabPopulateOff), SR_SETTINGS_AUDIO_TAB_HASH, enumSource, &chain.head);
    CHECK(g_stockTabCalls == 1 && g_stockTabAdder == enumSource && g_stockTabEnum == &chain.head);
    CHECK(g_rows.size() == 12);
    CHECK(g_lastAddRowCtx == static_cast<void*>(&chain.adderCtx));
    CHECK(g_lastAddRowCtx != enumSource);
    if (!g_rows.empty())
      for (auto& r : g_rows) CHECK(r.adder == static_cast<void*>(&chain.adderCtx));
    checkRow0Attrs();
    void* provider0 = g_rows.empty() ? nullptr : g_rows[0].provider;
    resetCounters();
    chain.init(0x7A62CA2D, mgrVa, fakeAddRowVa());
    populate(va(kTabPopulateOff), 0x7A62CA2D, enumSource, &chain.head);  // Graphics tab
    CHECK(g_stockTabCalls == 1 && g_rows.empty() && g_lastAddRowCtx == nullptr);

    // 2) NOSAVE: a direct call's return address is not commitRet; the arena helper's is.
    {
      CHECK(provider0 != nullptr);
      const uint64_t vt = provider0 ? readT<uint64_t>(provider0) : 0;
      auto* vtab = vt ? reinterpret_cast<uint64_t*>(vt) : nullptr;
      const auto query = vtab ? reinterpret_cast<QueryFn>(vtab[1]) : nullptr;
      CHECK(query != nullptr);
      const uint32_t before = menu.stats().resetCalls;
      const void* r = query ? query(provider0, attrHash(SR_ATTR_NOSAVE)) : nullptr;
      CHECK(r != nullptr && readT<uint32_t>(r) == 1);
      CHECK(menu.stats().resetCalls == before);
      // Arena helper: sub rsp,8; call *slot(prop_query); add rsp,8; ret (return addr = helper+10).
      const uint8_t hpre[] = {0x48, 0x83, 0xEC, 0x08, 0xFF, 0x15};
      const uint8_t hpost[] = {0x48, 0x83, 0xC4, 0x08, 0xC3};
      std::memcpy(g_arena + kNosaveHelperOff, hpre, sizeof hpre);
      putRel32(kNosaveHelperOff + 6, kNosaveHelperOff + 10, kNosaveSlotOff);
      std::memcpy(g_arena + kNosaveHelperOff + 10, hpost, sizeof hpost);
      put64(kNosaveSlotOff, vtab ? vtab[1] : 0);
      sharedState()->commitRetAddr = va(kNosaveHelperOff) + 10;
      const auto helper = reinterpret_cast<QueryFn>(reinterpret_cast<void*>(va(kNosaveHelperOff)));
      const void* r2 = helper(provider0, attrHash(SR_ATTR_NOSAVE));
      CHECK(r2 != nullptr && readT<uint32_t>(r2) == 1);
      CHECK(menu.stats().resetCalls == before + 1);
      sharedState()->commitRetAddr = va(kCommitRetOff);
    }

    // 3) Text lookup hits for section + every title/desc; vtable[0]/[1] must not trap.
    {
      using GetString = const char* (*)(void*);
      using Dtor = void (*)(void*);
      std::vector<std::pair<uint32_t, const char*>> want;
      want.push_back({sr::SettingsMenu::joaat("Radio 305"), "Radio 305"});
      for (int i = 0; i < 12; ++i) {
        want.push_back({sr::SettingsMenu::joaat(kTitles[i]), kTitles[i]});
        want.push_back({sr::SettingsMenu::joaat(kDescs[i]), kDescs[i]});
      }
      const uint32_t hits0 = menu.stats().textHits;
      for (auto& [hash, str] : want) {
        const uint64_t objVa = textCall(0xAAAA, hash, 0xBBBB, 0xCCCC);
        CHECK(objVa != 0);
        if (!objVa) continue;
        auto* obj = reinterpret_cast<uint64_t*>(objVa);
        CHECK(obj[0] == va(kBlockOff + SR_OFF_SETTINGS_DATA) + offsetof(SettingsShared, textVtable));
        CHECK(std::strcmp(reinterpret_cast<const char*>(obj[1]), str) == 0);
        auto* vt = reinterpret_cast<uint64_t*>(obj[0]);
        CHECK(reinterpret_cast<GetString>(vt[2])(reinterpret_cast<void*>(objVa)) != nullptr);
        CHECK(std::strcmp(reinterpret_cast<GetString>(vt[2])(reinterpret_cast<void*>(objVa)), str) == 0);
        reinterpret_cast<Dtor>(vt[0])(reinterpret_cast<void*>(objVa));
        reinterpret_cast<Dtor>(vt[1])(reinterpret_cast<void*>(objVa));
        CHECK(g_dtorCalled == 0);
      }
      CHECK(menu.stats().textHits == hits0 + uint32_t(want.size()));
      // Miss: tail-jump through the 6-byte trampoline with all four arg registers intact.
      const uint32_t unknown = 0xDEADBEEF;
      for (auto& [hash, str] : want) { (void)str; CHECK(hash != unknown); }
      CHECK(textCall(0x1111, unknown, 0x3333, 0x4444) == kStockSentinel);
      CHECK(textSave(0) == 0x1111 && textSave(1) == unknown && textSave(2) == 0x3333 && textSave(3) == 0x4444);
      CHECK(textSave(6) == 1);
      CHECK(menu.stats().textHits == hits0 + uint32_t(want.size()));
    }

    // 4) Live value sync in step().
    {
      sharedState()->audioCalls = 1;  // Audio populate above ran first; pin it for step().
      sr::SettingsValues live = initialValues();
      sr::SettingsValues out = live;
      int32_t* vals = sharedState()->values;
      auto slot = [&](int i) { return reinterpret_cast<uint8_t*>(&vals[i]); };
      // BOOL: a 1-byte GTA write turning Wheel Icon off.
      *slot(9) = 0;
      CHECK(menu.step(100.0, live, out) && out.wheelIcon == false && vals[9] == 0);
      live.wheelIcon = false;
      // UINT32 out of range: 999 clamps to 100 and raw memory is clamped back.
      const int32_t v999 = 999;
      std::memcpy(slot(0), &v999, 4);
      out = live;
      CHECK(menu.step(101.0, live, out) && out.volume == 100 && vals[0] == 100);
      live.volume = 100;
      // INT32 negative gain in range, then an out-of-range gain clamping high.
      const int32_t neg = -15;
      std::memcpy(slot(1), &neg, 4);
      out = live;
      CHECK(menu.step(102.0, live, out) && out.boostDb == -15 && vals[1] == -15);
      live.boostDb = -15;
      const int32_t big = 999;
      std::memcpy(slot(2), &big, 4);
      out = live;
      CHECK(menu.step(103.0, live, out) && out.musicBoostDb == 18 && vals[2] == 18);
      live.musicBoostDb = 18;
      // INT32 gain on the AirPlay row (index 3): a negative value in range reads back as is.
      const int32_t airNeg = -9;
      std::memcpy(slot(3), &airNeg, 4);
      out = live;
      CHECK(menu.step(103.5, live, out) && out.airplayBoostDb == -9 && vals[3] == -9);
      live.airplayBoostDb = -9;
      // Host-side change: coverSource=2 is written back to the game slot, not reported.
      live.coverSource = 2;
      out = live; out.coverSource = -777;
      CHECK(!menu.step(104.0, live, out));
      CHECK(vals[8] == 2 && out.coverSource == -777);
    }
    menu.remove(false);
    CHECK(menu.status() == sr::SettingsMenu::Status::Removed);
    CHECK(std::memcmp(g_arena + kTextLookupOff, g_origText, 8) == 0);
    CHECK(std::memcmp(g_arena + kTabPopulateOff, g_origTab, 8) == 0);
  }
  (void)ourTabVa; (void)ourTextVa;
    // 5) Foreign chaining on both entries, then a third mod overwrites tab_populate.
  {
    setupArena(true);
    uint8_t foreignText[8], foreignTab[8];
    std::memcpy(foreignText, g_origText, 8);
    std::memcpy(foreignTab, g_origTab, 8);
    sr::SettingsMenu menu(local, blockVa, makeAddrs(), initialValues(), makeOpts());
    CHECK(menu.install(false) && menu.status() == sr::SettingsMenu::Status::Active);
    CHECK(menu.chainedTextLookup() && menu.chainedTabPopulate());
    CHECK(sharedState()->origTextLookupFn == va(kForeignTextStubOff));
    CHECK(sharedState()->origTabEnumFn == va(kForeignTabStubOff));
    resetCounters();
    chain.init(SR_SETTINGS_AUDIO_TAB_HASH, mgrVa, fakeAddRowVa());
    populate(va(kTabPopulateOff), SR_SETTINGS_AUDIO_TAB_HASH, enumSource, &chain.head);
    CHECK(g_foreignTabCalls == 1 && g_foreignTabAdder == enumSource && g_foreignTabEnum == &chain.head);
    CHECK(g_stockTabCalls == 1 && g_rows.size() == 12);
    CHECK(g_lastAddRowCtx == static_cast<void*>(&chain.adderCtx) && g_lastAddRowCtx != enumSource);
    const uint32_t titleHash = sr::SettingsMenu::joaat(kTitles[0]);
    CHECK(textCall(1, titleHash, 3, 4) != 0 && g_foreignTextCalls == 0);  // hit: ours
    CHECK(textCall(0x1111, 0xDEADBEEF, 0x3333, 0x4444) == kForeignSentinel);  // miss: foreign
    CHECK(g_foreignTextCalls == 1 && g_foreignTextRegs[0] == 0x1111 && g_foreignTextRegs[1] == 0xDEADBEEF &&
          g_foreignTextRegs[2] == 0x3333 && g_foreignTextRegs[3] == 0x4444);
    // Third mod installs its own E8 over tab_populate.
    putCallOrJmp(kTabPopulateOff, 0xE8, kThirdTabStubOff);
    g_arena[kTabPopulateOff + 5] = g_arena[kTabPopulateOff + 6] = g_arena[kTabPopulateOff + 7] = 0x90;
    uint8_t thirdTab[8];
    std::memcpy(thirdTab, g_arena + kTabPopulateOff, 8);
    menu.remove(false);
    CHECK(menu.status() == sr::SettingsMenu::Status::Removed);
    CHECK(std::memcmp(g_arena + kTabPopulateOff, thirdTab, 8) == 0);       // not clobbered
    CHECK(std::memcmp(g_arena + kTextLookupOff, foreignText, 8) == 0);     // ours restored to foreign
    CHECK(sharedState()->enabled == 0);
    resetCounters();
    chain.init(SR_SETTINGS_AUDIO_TAB_HASH, mgrVa, fakeAddRowVa());
    populate(va(kTabPopulateOff), SR_SETTINGS_AUDIO_TAB_HASH, enumSource, &chain.head);
    CHECK(g_thirdTabCalls == 1 && g_stockTabCalls == 0 && g_rows.empty());  // third mod still owns it
    // Disabled stub is a pure pass-through: stock (via foreign) runs, zero rows injected.
    resetCounters();
    chain.init(SR_SETTINGS_AUDIO_TAB_HASH, mgrVa, fakeAddRowVa());
    populate(ourTabVa, SR_SETTINGS_AUDIO_TAB_HASH, enumSource, &chain.head);
    CHECK(g_foreignTabCalls == 1 && g_foreignTabAdder == enumSource && g_foreignTabEnum == &chain.head);
    CHECK(g_rows.empty() && g_lastAddRowCtx == nullptr);
    // text_lookup now passes straight to the foreign handler, even for a known hash.
    resetCounters();
    CHECK(textCall(0x2222, titleHash, 0x3333, 0x4444) == kForeignSentinel && g_foreignTextCalls == 1);
    CHECK(g_foreignTextRegs[1] == titleHash);
    // And the disabled text stub itself tail-jumps to the foreign handler on (any) miss.
    resetCounters();
    const auto textStub = reinterpret_cast<TextFn>(reinterpret_cast<void*>(ourTextVa));
    CHECK(textStub(0x2222, titleHash, 0x3333, 0x4444) == kForeignSentinel && g_foreignTextCalls == 1);
    (void)foreignTab;
  }

  // 6) Guardrails and partial-install rollback.
  {
    setupArena(false);
    put64(kPoolGlobalOff, 0);  // poolPtr == 0
    sr::SettingsMenu menu(local, blockVa, makeAddrs(), initialValues(), makeOpts());
    CHECK(!menu.install(false) && menu.status() == sr::SettingsMenu::Status::Retryable);
    CHECK(std::memcmp(g_arena + kTextLookupOff, g_origText, 8) == 0);
  }
  {
    setupArena(false);
    put32(kAttrsOff + uint32_t(SR_ATTR_TITLE) * 4, 0);  // one hash not ready
    sr::SettingsMenu menu(local, blockVa, makeAddrs(), initialValues(), makeOpts());
    CHECK(!menu.install(false) && menu.status() == sr::SettingsMenu::Status::Retryable);
  }
  {
    setupArena(false);
    put32(kPoolHdrOff + 0x10, 120);  // used 120 + 12 rows >= cap 128: pool full
    sr::SettingsMenu menu(local, blockVa, makeAddrs(), initialValues(), makeOpts());
    CHECK(!menu.install(false) && menu.status() == sr::SettingsMenu::Status::Refused);
  }
  {
    setupArena(false);
    g_arena[kTextLookupOff] = 0x90;  // bad bytes at text_lookup
    sr::SettingsMenu menu(local, blockVa, makeAddrs(), initialValues(), makeOpts());
    CHECK(!menu.install(false) && menu.status() == sr::SettingsMenu::Status::Refused);
    CHECK(std::memcmp(g_arena + kTabPopulateOff, g_origTab, 8) == 0);
  }
  {
    setupArena(false);
    sr::SettingsMenu menu(local, blockVa, makeAddrs(), initialValues(), makeOpts());
    local.failNextWriteTo(va(kTabPopulateOff));
    CHECK(!menu.install(false) && menu.status() == sr::SettingsMenu::Status::Refused);
    CHECK(std::memcmp(g_arena + kTextLookupOff, g_origText, 8) == 0);  // rolled back
    CHECK(std::memcmp(g_arena + kTabPopulateOff, g_origTab, 8) == 0);
    local.clearFail();
    CHECK(menu.install(false) && menu.status() == sr::SettingsMenu::Status::Active);
    menu.remove(false);
    CHECK(std::memcmp(g_arena + kTextLookupOff, g_origText, 8) == 0);
    CHECK(std::memcmp(g_arena + kTabPopulateOff, g_origTab, 8) == 0);
  }
  {
    setupArena(false);  // clean stock remove(false) restores both entries byte-for-byte
    sr::SettingsMenu menu(local, blockVa, makeAddrs(), initialValues(), makeOpts());
    CHECK(menu.install(false));
    CHECK(g_arena[kTextLookupOff] == 0xE9 && g_arena[kTabPopulateOff] == 0xE8);
    menu.remove(false);
    CHECK(menu.status() == sr::SettingsMenu::Status::Removed && sharedState()->enabled == 0);
    CHECK(std::memcmp(g_arena + kTextLookupOff, g_origText, 8) == 0);
    CHECK(std::memcmp(g_arena + kTabPopulateOff, g_origTab, 8) == 0);
    resetCounters();
    chain.init(SR_SETTINGS_AUDIO_TAB_HASH, mgrVa, fakeAddRowVa());
    populate(va(kTabPopulateOff), SR_SETTINGS_AUDIO_TAB_HASH, enumSource, &chain.head);
    CHECK(g_stockTabCalls == 1 && g_rows.empty());
    CHECK(textCall(1, 0xDEADBEEF, 3, 4) == kStockSentinel);
  }
  testRegisterPreservation();
  testClosureChainGuard();
  testReuseReattach();
  testReuseOldBoolWheelHintNoAudio();
  testReuseOldBoolWheelHintAfterAudio();
  testReinstallAfterCleanRemoveSchemaDrift();
  testReuseSameTypeBoundsOrAuxDrift();
  testChangedMaskIsolation();
  testAirPlayGainSlider();
  testNoCoversRowCount();
  testTeardownZeroGuard();
  testUnmatchedCapture();
  testPatchAndEnableRollbacks();
  testFreshInstallUnreadableStateFailsClosed();
  testConsecutiveCleanReinstallPreservesAudioCalls();
  munmap(mem, kArenaSize);
  std::printf("%s (%d failure(s))\n", g_fail ? "FAILED" : "ok", g_fail);
  return g_fail ? 1 : 0;
}
}  // namespace

int main() { return runMain(); }
