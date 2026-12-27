// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 ZackBeal
// EvictHook on the host, executed for real: the kEvictStub bytes run in an RWX block laid out like
// the game's (stub at +0x38600, state at +0x38700), the two predicate slots live in fake vtables,
// and the original predicates are tiny machine-code functions. Register preservation is checked by
// an asm harness that poisons the argument and callee-saved registers around the call.
#include <sys/mman.h>

#include <cstddef>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <utility>
#include <vector>

#include "game/evict/evict_bin.h"
#include "game/evict_hook.hpp"
#include "game/game_memory.hpp"

int g_fail = 0;
#define CHECK(c)                                                                  \
  do {                                                                            \
    if (!(c)) std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #c), ++g_fail; \
  } while (0)

// poison_call(fn, emitter, station, out): calls fn(rdi = emitter, rsi = station) with rdx, rcx,
// r8, r9, rbx, r12..r15 set to known values, then stores what they hold after the call:
// out[0..8] = rdx, rcx, r8, r9, rbx, r12, r13, r14, r15 and out[9] = rsp - rsp_before (0 expected).
// Returns the call's rax.
extern "C" uint64_t poison_call(uint64_t fn, uint64_t emitter, uint64_t station, uint64_t* out);
asm(R"(
  .pushsection .text
  .globl poison_call
  .type poison_call,@function
poison_call:
  push %rbx
  push %rbp
  push %r12
  push %r13
  push %r14
  push %r15
  push %rcx
  mov %rdi, %r12
  mov %rsp, %rbp
  movabsq $0xB0B0B0B0B0B0B0B0, %rbx
  movabsq $0xD1D1D1D1D1D1D1D1, %r13
  movabsq $0xE2E2E2E2E2E2E2E2, %r14
  movabsq $0xF3F3F3F3F3F3F3F3, %r15
  mov %rsi, %rdi
  mov %rdx, %rsi
  movabsq $0x1111111111111111, %rdx
  movabsq $0x2222222222222222, %rcx
  movabsq $0x3333333333333333, %r8
  movabsq $0x4444444444444444, %r9
  call *%r12
  mov (%rsp), %r10
  mov %rdx, 0(%r10)
  mov %rcx, 8(%r10)
  mov %r8, 16(%r10)
  mov %r9, 24(%r10)
  mov %rbx, 32(%r10)
  mov %r12, 40(%r10)
  mov %r13, 48(%r10)
  mov %r14, 56(%r10)
  mov %r15, 64(%r10)
  mov %rsp, %r11
  sub %rbp, %r11
  mov %r11, 72(%r10)
  pop %rcx
  pop %r15
  pop %r14
  pop %r13
  pop %r12
  pop %rbp
  pop %rbx
  ret
  .popsection
)");

namespace {

// Writes are logged; a write to failAt fails once (onFail runs first, to model someone else's
// write in the middle of ours).
class LocalMemory final : public sr::GameMemory {
 public:
  bool attach() override { return true; }
  bool attached() const override { return true; }
  bool read(uint64_t va, void* d, size_t n) override {
    std::memcpy(d, reinterpret_cast<void*>(va), n);
    if (staleReads > 0 && va == staleReadAt) {
      --staleReads;
      std::memcpy(d, &staleReadValue, n < sizeof staleReadValue ? n : sizeof staleReadValue);
    }
    return true;
  }
  bool write(uint64_t va, const void* s, size_t n) override {
    ++writes;
    log.emplace_back(va, n);
    uint64_t v = 0;
    std::memcpy(&v, s, n < sizeof v ? n : sizeof v);
    logVal.emplace_back(v);
    if (failAt && va == failAt) {
      if (failSkip) {
        --failSkip;
      } else {
        failAt = 0;
        if (onFail) onFail();
        return false;
      }
    }
    std::memcpy(reinterpret_cast<void*>(va), s, n);
    if (onWrite) onWrite(va, n);
    return true;
  }
  int writes = 0;
  std::vector<std::pair<uint64_t, size_t>> log;
  std::vector<uint64_t> logVal;
  uint64_t failAt = 0;
  unsigned failSkip = 0;
  std::function<void()> onFail;
  std::function<void(uint64_t, size_t)> onWrite;
  uint64_t staleReadAt = 0;
  uint64_t staleReadValue = 0;
  int staleReads = 0;
};

constexpr size_t kBlockSize = 0x40000;  // > EvictHook::kOffEnd
constexpr uint64_t kVehOrigAt = 0x1000, kPortOrigAt = 0x1010;  // the original predicates (code in the block)
constexpr uint64_t kSlotOff = 0x20;                              // the predicate slot in both vtables
constexpr uint8_t kAssetOff = 0x10, kReceptionOff = 0x2C, kPredOff = 0x40;  // fields in a station

// A fake station: its asset id at +0x10, its reception float at +0x2C, a predicate byte at +0x40.
struct Station {
  alignas(8) uint8_t b[0x80] = {};
};

using Pred = uint64_t (*)(void*, const void*);

uint64_t va(const void* p) { return reinterpret_cast<uintptr_t>(p); }

void setAsset(Station& s, uint64_t a) { std::memcpy(s.b + kAssetOff, &a, 8); }
void setPred(Station& s, uint8_t p) { s.b[kPredOff] = p; }
uint32_t recvBits(const Station& s) {
  uint32_t v = 0;
  std::memcpy(&v, s.b + kReceptionOff, 4);
  return v;
}
void setRecv(Station& s, uint32_t bits) { std::memcpy(s.b + kReceptionOff, &bits, 4); }
uint64_t callVia(uint64_t fn, const Station* s) {
  return reinterpret_cast<Pred>(static_cast<uintptr_t>(fn))(nullptr, s);
}

constexpr uint32_t kOne = 0x3f800000u;  // 1.0f
constexpr uint64_t kAsset = 0xA55E0001ULL;

// The block (RWX), the vtables (RW), the two original predicates, and the address set for them.
class Rig {
 public:
  // probe: the originals return the reception bits (mov eax, [rsi+0x2C]) instead of the byte at
  // +0x40 (movzx eax, byte [rsi+0x40]), so a test can see the reception before the original runs.
  explicit Rig(bool probe) {
    block_ = static_cast<uint8_t*>(mmap(nullptr, kBlockSize, PROT_READ | PROT_WRITE | PROT_EXEC,
                                        MAP_PRIVATE | MAP_ANONYMOUS, -1, 0));
    vt_ = static_cast<uint8_t*>(mmap(nullptr, 0x2000, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0));
    if (block_ == MAP_FAILED || vt_ == MAP_FAILED) {
      std::printf("SKIP: no RWX page on this host\n");
      std::exit(0);
    }
    const uint8_t pred[] = {0x0F, 0xB6, 0x46, kPredOff, 0xC3};  // movzx eax, byte ptr [rsi+0x40]; ret
    const uint8_t prb[] = {0x8B, 0x46, kReceptionOff, 0xC3};    // mov eax, dword ptr [rsi+0x2C]; ret
    const uint8_t* code = probe ? prb : pred;
    const size_t n = probe ? sizeof prb : sizeof pred;
    std::memcpy(block_ + kVehOrigAt, code, n);
    std::memcpy(block_ + kPortOrigAt, code, n);
    uint8_t* pvt = vt_ + 0x1000;
    for (unsigned i = 0; i < 4; ++i) {
      addrs.vehChecks[i] = 0xAB00 + i;
      addrs.portChecks[i] = 0xCD00 + i;
      std::memcpy(vt_ + 8 * i, &addrs.vehChecks[i], 8);
      std::memcpy(pvt + 8 * i, &addrs.portChecks[i], 8);
    }
    addrs.vehVtable = va(vt_);
    addrs.portVtable = va(pvt);
    addrs.vehOrig = block() + kVehOrigAt;
    addrs.portOrig = block() + kPortOrigAt;
    addrs.evictSlot = kSlotOff;
    addrs.assetOff = kAssetOff;
    addrs.receptionOff = kReceptionOff;
    poke(vehSlotVa(), addrs.vehOrig);
    poke(portSlotVa(), addrs.portOrig);
  }
  ~Rig() {
    munmap(block_, kBlockSize);
    munmap(vt_, 0x2000);
  }
  Rig(const Rig&) = delete;
  Rig& operator=(const Rig&) = delete;

  uint64_t block() const { return va(block_); }
  uint64_t stub() const { return block() + sr::EvictHook::kOffStub; }
  uint64_t state() const { return block() + sr::EvictHook::kOffState; }
  uint64_t vehSlotVa() const { return addrs.vehVtable + kSlotOff; }
  uint64_t portSlotVa() const { return addrs.portVtable + kSlotOff; }
  uint64_t slot(bool veh) const {
    uint64_t v = 0;
    std::memcpy(&v, reinterpret_cast<void*>(veh ? vehSlotVa() : portSlotVa()), 8);
    return v;
  }
  // Raw writes: the game (or another mod) changing memory behind the hook's back.
  void poke(uint64_t at, uint64_t v) { std::memcpy(reinterpret_cast<void*>(at), &v, 8); }
  void pokeBytes(uint64_t at, const void* p, size_t n) { std::memcpy(reinterpret_cast<void*>(at), p, n); }
  sr::EvictShared shared() const {
    sr::EvictShared s{};
    std::memcpy(&s, block_ + sr::EvictHook::kOffState, sizeof s);
    return s;
  }
  uint8_t stubByte(uint64_t off) const { return block_[sr::EvictHook::kOffStub + off]; }
  bool stubZero() const {
    for (size_t i = 0; i < 0x100; ++i)
      if (block_[sr::EvictHook::kOffStub + i]) return false;
    return true;
  }

  LocalMemory mem;
  sr::EvictAddrs addrs;

 private:
  uint8_t* block_ = nullptr;
  uint8_t* vt_ = nullptr;
};

void testDispatch() {  // veh and port entries: reception 0 -> 1.0f before the original runs
  Rig r(true);
  Station s{};
  setAsset(s, kAsset);
  sr::EvictHook h(r.mem, r.addrs, r.block());
  CHECK(h.arm(va(&s), kAsset));
  CHECK(h.armed());
  CHECK(r.slot(true) == r.stub() + kEvictVehEntry);
  CHECK(r.slot(false) == r.stub() + kEvictPortEntry);
  CHECK(recvBits(s) == 0);
  CHECK(callVia(r.slot(true), &s) == kOne);  // the original saw the reception already set
  CHECK(recvBits(s) == kOne);
  setRecv(s, 0);
  CHECK(callVia(r.slot(false), &s) == kOne);
  CHECK(recvBits(s) == kOne);
}

void testPredicateReturns() {  // the original's 0 and 1 come back unchanged through both entries
  Rig r(false);
  Station s{};
  setAsset(s, kAsset);
  sr::EvictHook h(r.mem, r.addrs, r.block());
  CHECK(h.arm(va(&s), kAsset));
  setPred(s, 0);
  CHECK(callVia(r.slot(true), &s) == 0);
  CHECK(callVia(r.slot(false), &s) == 0);
  setPred(s, 1);
  CHECK(callVia(r.slot(true), &s) == 1);
  CHECK(callVia(r.slot(false), &s) == 1);
  CHECK(recvBits(s) == kOne);
}

void testMismatchLeavesReception() {  // a different station, or the same station with another asset
  Rig r(true);
  Station s{}, other{};
  setAsset(s, kAsset);
  setAsset(other, kAsset);
  sr::EvictHook h(r.mem, r.addrs, r.block());
  CHECK(h.arm(va(&s), kAsset));
  CHECK(callVia(r.slot(true), &other) == 0);  // targetStation mismatch
  CHECK(recvBits(other) == 0);
  CHECK(callVia(r.slot(false), &other) == 0);
  CHECK(recvBits(other) == 0);
  setAsset(s, kAsset + 1);  // targetAsset mismatch
  CHECK(callVia(r.slot(true), &s) == 0);
  CHECK(recvBits(s) == 0);
  CHECK(callVia(r.slot(false), &s) == 0);
  CHECK(recvBits(s) == 0);
}

void testSeqlockOddBypasses() {  // a writer in progress (odd seq) makes the stub pass through
  Rig r(true);
  Station s{};
  setAsset(s, kAsset);
  sr::EvictHook h(r.mem, r.addrs, r.block());
  CHECK(h.arm(va(&s), kAsset));
  const uint32_t odd = 5, even = 6;
  r.pokeBytes(r.state() + offsetof(sr::EvictShared, seq), &odd, 4);
  CHECK(callVia(r.slot(true), &s) == 0);  // the original here is the reception probe: 0 = untouched
  CHECK(recvBits(s) == 0);
  r.pokeBytes(r.state() + offsetof(sr::EvictShared, seq), &even, 4);
  CHECK(callVia(r.slot(true), &s) == kOne);
  CHECK(recvBits(s) == kOne);
}

void testFingerprintRefuses() {  // a changed vtable fingerprint: refused before any write
  Rig r(true);
  Station s{};
  setAsset(s, kAsset);
  sr::EvictAddrs a = r.addrs;
  a.portChecks[2] ^= 1;
  sr::EvictHook h(r.mem, a, r.block());
  const int before = r.mem.writes;
  CHECK(!h.arm(va(&s), kAsset));
  CHECK(r.mem.writes == before);
  CHECK(r.slot(true) == r.addrs.vehOrig && r.slot(false) == r.addrs.portOrig);
  CHECK(!h.armed());
  CHECK(r.stubZero());
}

void testForeignSlotRefuses() {  // another owner in one slot: nothing is written, not even the stub
  Rig r(true);
  Station s{};
  setAsset(s, kAsset);
  r.poke(r.portSlotVa(), 0xDEAD0000ULL);
  sr::EvictHook h(r.mem, r.addrs, r.block());
  const int before = r.mem.writes;
  CHECK(!h.arm(va(&s), kAsset));
  CHECK(r.mem.writes == before);
  CHECK(r.slot(true) == r.addrs.vehOrig);
  CHECK(r.slot(false) == 0xDEAD0000ULL);
  CHECK(r.stubZero());
  CHECK(r.shared().magic == 0);
}

void testSecondWriteFailRollsBack() {  // the port swap fails: the veh slot goes back to its original
  Rig r(true);
  Station s{};
  setAsset(s, kAsset);
  r.mem.failAt = r.portSlotVa();
  sr::EvictHook h(r.mem, r.addrs, r.block());
  CHECK(!h.arm(va(&s), kAsset));
  CHECK(r.slot(true) == r.addrs.vehOrig);
  CHECK(r.slot(false) == r.addrs.portOrig);
  CHECK(!h.armed());
  CHECK(r.shared().enabled == 0);
}

void testRollbackLeavesForeignVeh() {  // ...but not if the veh slot became someone else's mid-rollback
  Rig r(true);
  Station s{};
  setAsset(s, kAsset);
  r.mem.failAt = r.portSlotVa();
  r.mem.onFail = [&r] { r.poke(r.vehSlotVa(), 0xBEEF0000ULL); };
  sr::EvictHook h(r.mem, r.addrs, r.block());
  CHECK(!h.arm(va(&s), kAsset));
  CHECK(r.slot(true) == 0xBEEF0000ULL);
  CHECK(r.slot(false) == r.addrs.portOrig);
}

void testPartialRecovery() {  // one slot ours, the other restored: the missing one is installed
  Rig r(true);
  Station s{};
  setAsset(s, kAsset);
  sr::EvictHook h1(r.mem, r.addrs, r.block());
  CHECK(h1.arm(va(&s), kAsset));
  r.poke(r.portSlotVa(), r.addrs.portOrig);  // the port slot went back to the original
  sr::EvictHook h2(r.mem, r.addrs, r.block());
  CHECK(h2.arm(va(&s), kAsset));
  CHECK(r.slot(true) == r.stub() + kEvictVehEntry && r.slot(false) == r.stub() + kEvictPortEntry);
  CHECK(r.shared().enabled == 1);
  CHECK(callVia(r.slot(false), &s) == kOne);

  // ...and when the missing slot is someone else's now: refused, and left disarmed
  r.poke(r.portSlotVa(), 0xDEAD0000ULL);
  sr::EvictHook h3(r.mem, r.addrs, r.block());
  CHECK(!h3.arm(va(&s), kAsset));
  CHECK(r.shared().enabled == 0);
  CHECK(r.slot(true) == r.stub() + kEvictVehEntry);
}

void testHotRestartWritesNoCodeOrOrigins() {  // a recognized prior state is reused, not rewritten
  Rig r(true);
  Station s{};
  setAsset(s, kAsset);
  sr::EvictHook h1(r.mem, r.addrs, r.block());
  CHECK(h1.arm(va(&s), kAsset));
  CHECK(h1.disarm());
  r.mem.log.clear();
  sr::EvictHook h2(r.mem, r.addrs, r.block());
  CHECK(h2.arm(va(&s), kAsset));
  CHECK(h2.armed());
  const uint64_t stubLo = r.stub(), stubHi = r.stub() + 0x100;
  const uint64_t fixedLo[] = {r.state() + offsetof(sr::EvictShared, vehOrig),
                              r.state() + offsetof(sr::EvictShared, assetOff)};
  const uint64_t fixedHi[] = {r.state() + offsetof(sr::EvictShared, portOrig) + 8,
                              r.state() + offsetof(sr::EvictShared, enabled)};
  for (const auto& [at, n] : r.mem.log) {
    CHECK(!(at < stubHi && at + n > stubLo));  // no stub code
    for (unsigned i = 0; i < 2; ++i) CHECK(!(at < fixedHi[i] && at + n > fixedLo[i]));  // no origFn or offset fields
  }
}

void testFailedRevalidationStaysDisarmed() {  // a recognized prior state that fails revalidation is disarmed
  Rig r(true);
  Station s{};
  setAsset(s, kAsset);
  sr::EvictHook h1(r.mem, r.addrs, r.block());
  CHECK(h1.arm(va(&s), kAsset));
  CHECK(r.shared().enabled == 1);

  const uint8_t good = r.stubByte(0x10);
  const uint8_t bad = static_cast<uint8_t>(good ^ 0xFF);
  r.pokeBytes(r.stub() + 0x10, &bad, 1);  // the stub no longer matches: prior not recognized
  sr::EvictHook h2(r.mem, r.addrs, r.block());
  CHECK(!h2.arm(va(&s), kAsset));
  CHECK(r.shared().enabled == 0);
  CHECK(!h2.armed());
  r.pokeBytes(r.stub() + 0x10, &good, 1);

  sr::EvictHook h3(r.mem, r.addrs, r.block());
  CHECK(h3.arm(va(&s), kAsset));
  CHECK(r.shared().enabled == 1);
  r.poke(r.portSlotVa(), 0xDEAD0000ULL);  // recognized, but a slot is now foreign
  sr::EvictHook h4(r.mem, r.addrs, r.block());
  CHECK(!h4.arm(va(&s), kAsset));
  CHECK(r.shared().enabled == 0);
}

void testTeardown() {  // remove() restores both slots; a foreign hook on top is left in place
  Rig r(true);
  Station s{};
  setAsset(s, kAsset);
  sr::EvictHook h(r.mem, r.addrs, r.block());
  CHECK(h.arm(va(&s), kAsset));
  CHECK(h.remove());
  CHECK(r.slot(true) == r.addrs.vehOrig && r.slot(false) == r.addrs.portOrig);
  CHECK(r.shared().enabled == 0);
  CHECK(!h.armed());

  sr::EvictHook h2(r.mem, r.addrs, r.block());
  CHECK(h2.arm(va(&s), kAsset));
  const uint64_t foreign = 0xF00D0000ULL;
  r.poke(r.vehSlotVa(), foreign);  // another hook stacked on top of ours
  CHECK(h2.remove());
  CHECK(r.slot(true) == foreign);
  CHECK(r.slot(false) == r.addrs.portOrig);
  CHECK(r.shared().enabled == 0);
  CHECK(r.shared().vehOrig == r.addrs.vehOrig && r.shared().portOrig == r.addrs.portOrig);
}

void testRefusalsAndDisarm() {
  Rig r(true);
  Station s{};
  setAsset(s, kAsset);
  sr::EvictHook h(r.mem, r.addrs, r.block());
  CHECK(!h.arm(0, kAsset));
  CHECK(!h.arm(va(&s), 0));
  CHECK(!h.armed());
  CHECK(r.shared().magic == 0);
  CHECK(h.arm(va(&s), kAsset));
  CHECK(h.disarm());
  CHECK(r.shared().enabled == 0);
  CHECK(callVia(r.slot(true), &s) == 0);  // disarmed: the original runs, reception untouched
  CHECK(recvBits(s) == 0);
  CHECK(h.disarm());
}

void testRegisterPreservation() {  // the real stub keeps rdx, rcx, r8, r9, rbx, r12..r15 and rsp
  Rig r(false);
  Station s{};
  setAsset(s, kAsset);
  setPred(s, 1);
  sr::EvictHook h(r.mem, r.addrs, r.block());
  CHECK(h.arm(va(&s), kAsset));
  const uint64_t emitter = 0x7E7E0000ULL;
  for (uint64_t fn : {r.slot(true), r.slot(false)}) {
    uint64_t out[10] = {};
    const uint64_t rax = poison_call(fn, emitter, va(&s), out);
    CHECK(rax == 1);
    CHECK(out[0] == 0x1111111111111111ULL);  // rdx
    CHECK(out[1] == 0x2222222222222222ULL);  // rcx
    CHECK(out[2] == 0x3333333333333333ULL);  // r8
    CHECK(out[3] == 0x4444444444444444ULL);  // r9
    CHECK(out[4] == 0xB0B0B0B0B0B0B0B0ULL);  // rbx
    CHECK(out[5] == fn);                     // r12 (the harness's own register)
    CHECK(out[6] == 0xD1D1D1D1D1D1D1D1ULL);  // r13
    CHECK(out[7] == 0xE2E2E2E2E2E2E2E2ULL);  // r14
    CHECK(out[8] == 0xF3F3F3F3F3F3F3F3ULL);  // r15
    CHECK(out[9] == 0);                      // rsp balanced
  }
  CHECK(recvBits(s) == kOne);
}

void testHotRestartSeamlessReuse() {  // both slots already ours: enable directly, no enabled=0 write
  Rig r(true);
  Station s{};
  setAsset(s, kAsset);
  sr::EvictHook h1(r.mem, r.addrs, r.block());
  CHECK(h1.arm(va(&s), kAsset));
  CHECK(r.shared().enabled == 1);
  const uint32_t seqBefore = r.shared().seq;
  r.mem.log.clear();
  r.mem.logVal.clear();
  sr::EvictHook h2(r.mem, r.addrs, r.block());
  CHECK(h2.arm(va(&s), kAsset));
  CHECK(h2.armed() && h2.needsDisarm());
  CHECK(r.shared().enabled == 1);
  CHECK(r.shared().seq >= seqBefore + 2);
  CHECK((r.shared().seq & 1) == 0);
  const uint64_t enabledVa = r.state() + offsetof(sr::EvictShared, enabled);
  int enabledWrites = 0;
  for (size_t i = 0; i < r.mem.log.size(); ++i) {
    if (r.mem.log[i].first == enabledVa) {
      ++enabledWrites;
      CHECK(r.mem.logVal[i] == 1);  // never an intermediate enabled=0 write
    }
  }
  CHECK(enabledWrites == 1);
  CHECK(r.slot(true) == r.stub() + kEvictVehEntry && r.slot(false) == r.stub() + kEvictPortEntry);
}

void testPortVerifyReadFailRollsBackBoth() {  // port write lands, verify-read fails: both slots restored
  Rig r(true);
  Station s{};
  setAsset(s, kAsset);
  bool armed = false;
  r.mem.onWrite = [&r, &armed](uint64_t at, size_t) {
    if (armed || at != r.portSlotVa()) return;
    armed = true;
    r.mem.staleReadAt = r.portSlotVa();
    r.mem.staleReadValue = r.addrs.portOrig;
    r.mem.staleReads = 1;
  };
  sr::EvictHook h(r.mem, r.addrs, r.block());
  CHECK(!h.arm(va(&s), kAsset));
  CHECK(!h.armed());
  CHECK(r.slot(true) == r.addrs.vehOrig);
  CHECK(r.slot(false) == r.addrs.portOrig);
  CHECK(r.shared().enabled == 0);
  bool vehRestored = false, portRestored = false;
  for (size_t i = 0; i < r.mem.log.size(); ++i) {
    if (r.mem.log[i].first == r.vehSlotVa() && r.mem.logVal[i] == r.addrs.vehOrig) vehRestored = true;
    if (r.mem.log[i].first == r.portSlotVa() && r.mem.logVal[i] == r.addrs.portOrig) portRestored = true;
  }
  CHECK(vehRestored && portRestored);
}

void testFinalEnableFailRollsBackFresh() {  // publish(1) fails after fresh install: disarm + rollback
  Rig r(true);
  Station s{};
  setAsset(s, kAsset);
  const uint64_t enabledVa = r.state() + offsetof(sr::EvictShared, enabled);
  r.mem.failAt = enabledVa;
  r.mem.failSkip = 1;  // let publish(0) through, fail publish(1)'s enabled write
  sr::EvictHook h(r.mem, r.addrs, r.block());
  CHECK(!h.arm(va(&s), kAsset));
  CHECK(!h.armed() && !h.needsDisarm());
  CHECK(r.slot(true) == r.addrs.vehOrig && r.slot(false) == r.addrs.portOrig);
  CHECK(r.shared().enabled == 0);
  CHECK((r.shared().seq & 1) == 0);
}

void testDisarmFailureRetries() {  // disarm failure keeps flags true; retry clears them
  Rig r(true);
  Station s{};
  setAsset(s, kAsset);
  const uint64_t seqVa = r.state() + offsetof(sr::EvictShared, seq);
  sr::EvictHook h(r.mem, r.addrs, r.block());
  CHECK(h.arm(va(&s), kAsset));
  CHECK(h.armed() && h.needsDisarm());
  r.mem.failAt = seqVa;
  CHECK(!h.disarm());
  CHECK(h.armed() && h.needsDisarm());
  CHECK(r.shared().enabled == 1);
  CHECK(h.disarm());
  CHECK(!h.armed() && !h.needsDisarm());
  CHECK(r.shared().enabled == 0);
  CHECK((r.shared().seq & 1) == 0);

  // A fresh controller still checks the block state and disarms inherited armed state.
  CHECK(h.arm(va(&s), kAsset));
  sr::EvictHook inherited(r.mem, r.addrs, r.block());
  CHECK(!inherited.armed() && !inherited.needsDisarm());
  CHECK(inherited.disarm());
  CHECK(!inherited.armed() && !inherited.needsDisarm());
  CHECK(r.shared().enabled == 0);

  // A failed disarm from a fresh controller keeps the retry flags set too.
  CHECK(h.arm(va(&s), kAsset));
  sr::EvictHook retry(r.mem, r.addrs, r.block());
  r.mem.failAt = seqVa;
  CHECK(!retry.disarm());
  CHECK(retry.armed() && retry.needsDisarm());
  CHECK(r.shared().enabled == 1);
  CHECK(retry.disarm());
  CHECK(!retry.armed() && !retry.needsDisarm());
  CHECK(r.shared().enabled == 0);
}

void testMidPublishOddSeqPassesAndRecovers() {  // failed publish leaves seq odd, then arm recovers it
  Rig r(true);
  Station s{};
  setAsset(s, kAsset);
  const uint64_t enabledVa = r.state() + offsetof(sr::EvictShared, enabled);
  r.mem.failAt = enabledVa;  // first publish(0)'s enabled write fails after seq went odd
  sr::EvictHook h(r.mem, r.addrs, r.block());
  CHECK(!h.arm(va(&s), kAsset));
  CHECK(!h.armed());
  CHECK(r.shared().magic == sr::EvictHook::kMagic);
  CHECK((r.shared().seq & 1) == 1);
  CHECK(r.slot(true) == r.addrs.vehOrig && r.slot(false) == r.addrs.portOrig);

  // Even with fields that would match, the odd seq makes the stub pass through untouched.
  const uint64_t st = va(&s), asset = kAsset;
  const uint32_t one = 1;
  r.pokeBytes(r.state() + offsetof(sr::EvictShared, targetStation), &st, 8);
  r.pokeBytes(r.state() + offsetof(sr::EvictShared, targetAsset), &asset, 8);
  r.pokeBytes(r.state() + offsetof(sr::EvictShared, enabled), &one, 4);
  setRecv(s, 0);
  CHECK(callVia(r.stub() + kEvictVehEntry, &s) == 0);  // probe original: reception untouched
  CHECK(recvBits(s) == 0);
  CHECK(callVia(r.stub() + kEvictPortEntry, &s) == 0);
  CHECK(recvBits(s) == 0);

  // The next arm sees the recognized partial state, fixes seq to even and enables cleanly.
  sr::EvictHook h2(r.mem, r.addrs, r.block());
  CHECK(h2.arm(va(&s), kAsset));
  CHECK(h2.armed());
  CHECK((r.shared().seq & 1) == 0);
  CHECK(r.shared().enabled == 1);
  CHECK(r.slot(true) == r.stub() + kEvictVehEntry && r.slot(false) == r.stub() + kEvictPortEntry);
  setRecv(s, 0);
  CHECK(callVia(r.slot(true), &s) == kOne);
  CHECK(recvBits(s) == kOne);
}

void testArmedForVerifiesSlots() {  // a clobbered slot is noticed live; disarm then re-arm works
  Rig r(true);
  Station s{};
  setAsset(s, kAsset);
  sr::EvictHook h(r.mem, r.addrs, r.block());
  CHECK(h.arm(va(&s), kAsset));
  CHECK(h.armedFor(va(&s), kAsset));
  CHECK(!h.armedFor(va(&s), kAsset + 1));
  CHECK(!h.armedFor(0, kAsset));

  // Another mod overwrites the vehicle slot: armedFor() sees it and drops the armed state.
  r.poke(r.vehSlotVa(), 0xDEAD0000ULL);
  CHECK(!h.armedFor(va(&s), kAsset));
  CHECK(!h.armed());
  CHECK(h.needsDisarm());
  // The other mod's hook goes away: the stale state disarms cleanly and the hook re-arms.
  r.poke(r.vehSlotVa(), r.addrs.vehOrig);
  CHECK(h.disarm());
  CHECK(h.arm(va(&s), kAsset));
  CHECK(h.armedFor(va(&s), kAsset));
  CHECK(r.shared().enabled == 1);

  // Same for the portable vtable slot.
  r.poke(r.portSlotVa(), 0xBEEF0000ULL);
  CHECK(!h.armedFor(va(&s), kAsset));
  CHECK(!h.armed());
  CHECK(h.needsDisarm());
  r.poke(r.portSlotVa(), r.addrs.portOrig);
  CHECK(h.disarm());
  CHECK(h.arm(va(&s), kAsset));
  CHECK(h.armedFor(va(&s), kAsset));
  CHECK(r.slot(true) == r.stub() + kEvictVehEntry && r.slot(false) == r.stub() + kEvictPortEntry);
  CHECK(r.shared().enabled == 1);
}

void testUnrecognizedPriorRefusesUntouched() {  // valid magic but different stub/orig: no overwrite
  Rig r(true);
  Station s{};
  setAsset(s, kAsset);
  sr::EvictShared prior{};
  prior.magic = sr::EvictHook::kMagic;
  prior.vehOrig = r.addrs.vehOrig + 0x40;
  prior.portOrig = r.addrs.portOrig + 0x40;
  prior.targetStation = va(&s);
  prior.targetAsset = kAsset;
  prior.assetOff = kAssetOff;
  prior.receptionOff = kReceptionOff;
  prior.enabled = 1;
  prior.seq = 2;
  r.pokeBytes(r.state(), &prior, sizeof prior);
  uint8_t foreignStub[0x100];
  for (size_t i = 0; i < sizeof foreignStub; ++i) foreignStub[i] = static_cast<uint8_t>(0xA0 + (i & 0x0F));
  r.pokeBytes(r.stub(), foreignStub, sizeof foreignStub);
  const uint64_t foreignVeh = prior.vehOrig, foreignPort = prior.portOrig;
  r.poke(r.vehSlotVa(), foreignVeh);
  r.poke(r.portSlotVa(), foreignPort);

  sr::EvictHook h(r.mem, r.addrs, r.block());
  CHECK(!h.arm(va(&s), kAsset));
  CHECK(!h.armed() && !h.needsDisarm());
  CHECK(r.shared().magic == sr::EvictHook::kMagic);
  CHECK(r.shared().vehOrig == prior.vehOrig && r.shared().portOrig == prior.portOrig);
  CHECK(r.shared().enabled == 0);
  CHECK((r.shared().seq & 1) == 0);
  CHECK(r.slot(true) == foreignVeh && r.slot(false) == foreignPort);
  uint8_t back[sizeof foreignStub];
  std::memcpy(back, reinterpret_cast<void*>(r.stub()), sizeof back);
  CHECK(std::memcmp(back, foreignStub, sizeof back) == 0);
}

}  // namespace

int main() {
  testDispatch();
  testPredicateReturns();
  testMismatchLeavesReception();
  testSeqlockOddBypasses();
  testFingerprintRefuses();
  testForeignSlotRefuses();
  testSecondWriteFailRollsBack();
  testRollbackLeavesForeignVeh();
  testPartialRecovery();
  testHotRestartWritesNoCodeOrOrigins();
  testFailedRevalidationStaysDisarmed();
  testTeardown();
  testRefusalsAndDisarm();
  testRegisterPreservation();
  testHotRestartSeamlessReuse();
  testPortVerifyReadFailRollsBackBoth();
  testFinalEnableFailRollsBackFresh();
  testDisarmFailureRetries();
  testMidPublishOddSeqPassesAndRecovers();
  testUnrecognizedPriorRefusesUntouched();
  testArmedForVerifiesSlots();
  std::printf("%s (%d failure(s))\n", g_fail ? "FAILED" : "ok", g_fail);
  return g_fail ? 1 : 0;
}
