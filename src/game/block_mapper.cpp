// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 ZackBeal
#include "block_mapper.hpp"

#include <algorithm>
#include <chrono>
#include <cstring>
#include <thread>

#include "../platform/platform.hpp"
#include "boot/boot_bin.h"
#include "game_kernel.hpp"
#include "game_memory.hpp"

namespace sr {

namespace {

bool emptyWindow(GameMemory& mem, GameKernel& kern, uint64_t gap) {
  // Never read a mapping known to lack read access: on consoles that enforce execute-only code,
  // the physical fallback of such a read can crash them. (Unmapped: the read just fails.)
  const int prot = kern.protection(gap, sizeof kBoot);
  if (prot >= 0 && !(prot & 1)) {
    logf("native: bootstrap window %#llx: not readable (protection %d): not used", (unsigned long long)gap, prot);
    return false;
  }
  uint8_t bytes[sizeof kBoot];
  if (!mem.read(gap, bytes, sizeof bytes)) {
    logf("native: bootstrap window %#llx: read failed", (unsigned long long)gap);
    return false;
  }
  for (size_t i = 0; i < sizeof bytes; ++i) {
    if (!bytes[i]) continue;
    const size_t aligned = i & ~size_t(7);
    uint64_t word;
    std::memcpy(&word, bytes + aligned, sizeof word);
    logf("native: bootstrap window %#llx: first nonzero byte at +%#zx (qword at +%#zx = %#llx)",
         (unsigned long long)gap, i, aligned, (unsigned long long)word);
    return false;
  }
  return true;
}

void logProtectionFailure(const char* what, uint64_t va, bool setCalled, bool setOk, int err,
                          int readBack) {
  const char* kind = !setCalled  ? "setter not called"
                     : !setOk    ? "setter failed"
                     : readBack < 0 ? "protection unreadable"
                                    : "unexpected protection";
  if (setCalled)
    logf("native: %s %#llx protection change failed: setProtection %s, SDK error %d, "
         "read back %d (%s), wanted 7",
         what, (unsigned long long)va, setOk ? "succeeded" : "failed", err, readBack, kind);
  else
    logf("native: %s %#llx protection change failed: setProtection not called, "
         "read back %d (%s), wanted 7",
         what, (unsigned long long)va, readBack, kind);
}

// Sets RWX and always reads the protection back, even when the setter failed.
bool setRwx(GameKernel& kern, const char* what, uint64_t va, size_t n, bool& setOk) {
  setOk = kern.setProtection(va, n, 7);
  const int err = setOk ? 0 : kern.lastError();
  const int readBack = kern.protection(va, n);
  if (setOk && readBack == 7) return true;
  logProtectionFailure(what, va, true, setOk, err, readBack);
  return false;
}

}  // namespace

double BlockMapper::now() const {
  if (now_) return now_();
  return std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch()).count();
}
void BlockMapper::sleep(double s) const {
  if (sleep_) return sleep_(s);
  std::this_thread::sleep_for(std::chrono::duration<double>(s));
}

uint64_t BlockMapper::map(const BlockSpec& s) {
  why_ = nullptr, retry_ = false, reused_ = false;
  // An earlier run in this game process already made it: reuse. Someone else's mapping: skip.
  std::vector<uint64_t> free;
  for (uint64_t b : s.blocks) {
    const int pb = kern_.protection(b, s.size);
    if (pb < 0) {
      free.push_back(b);
      continue;
    }
    if (!s.ours || !s.ours(b)) {
      logf("native: %#llx is already mapped by something else: not using it", (unsigned long long)b);
      continue;
    }
    if (pb != 7) {
      bool setOk = false;
      const bool ok = setRwx(kern_, "existing block", b, s.size, setOk);
      if (!setOk) return fail("existing block: protection change failed", false);
      if (!ok) return fail("existing block is not RWX", false);
    } else {
      const int readBack = kern_.protection(b, s.size);
      if (readBack != 7) {
        logProtectionFailure("existing block", b, false, false, 0, readBack);
        return fail("existing block is not RWX", false);
      }
    }
    reused_ = true;
    return b;
  }
  if (free.empty()) return fail("every block address is taken by something else", false);
  BlockSpec t = s;
  if (!s.gaps.empty()) {  // the bootstrap window: the first free candidate, picked before any write
    t.gap = 0;
    // In order, except that once a shared window is in use (another mod works there), the
    // remaining shared ones are tried only after all the others: don't race that mod for its area.
    const size_t shared = std::min(s.sharedGaps, s.gaps.size());
    size_t i = 0;
    while (i < shared && !t.gap) {  // the shared ones in order, until one is in use
      const uint64_t g = s.gaps[i++];
      if (!emptyWindow(mem_, kern_, g)) break;
      t.gap = g;
    }
    for (size_t j = shared; j < s.gaps.size() && !t.gap; ++j)  // then the others
      if (emptyWindow(mem_, kern_, s.gaps[j])) t.gap = s.gaps[j];
    for (; i < shared && !t.gap; ++i)  // the rest of the shared ones last
      if (emptyWindow(mem_, kern_, s.gaps[i])) t.gap = s.gaps[i];
    if (!t.gap) return fail("no free bootstrap window", false);
  }
  for (uint64_t b : free) {
    const uint64_t got = mapAt(t, b);
    if (got || !refused_) return got;
    logf("native: the game's mmap refused %#llx: trying the next address", (unsigned long long)b);
  }
  return 0;  // (why_: the last refusal)
}

uint64_t BlockMapper::mapAt(const BlockSpec& s, uint64_t block) {
  why_ = nullptr, retry_ = false, refused_ = false;
  // 1. libkernel's mmap / __error in the game, cross-checked against the game's own imports
  const uint64_t fnMmap = kern_.libkernelSymbol(kNidMmap);
  const uint64_t fnMprot = kern_.libkernelSymbol(kNidMprotect), fnErr = kern_.libkernelSymbol(kNidError);
  uint64_t gotMprot = 0, gotErr = 0;
  mem_.read(s.gotMprotect, &gotMprot, 8);
  mem_.read(s.gotError, &gotErr, 8);
  if (!fnMmap || !fnMprot || fnMprot != gotMprot || !fnErr || fnErr != gotErr) {
    logf("native: libkernel lookup: mmap %#llx, sceKernelMprotect %#llx (GOT %#llx), __error %#llx (GOT %#llx)",
         (unsigned long long)fnMmap, (unsigned long long)fnMprot, (unsigned long long)gotMprot,
         (unsigned long long)fnErr, (unsigned long long)gotErr);
    return fail("libkernel lookup does not match the game's imports", true);
  }

  // 2. the gap and the slot
  uint8_t zero[sizeof kBoot] = {};
  if (!emptyWindow(mem_, kern_, s.gap)) return fail("bootstrap gap not free", false);
  uint64_t old = 0;
  if (!mem_.read(s.slot, &old, 8) || !old || old == s.gap) return fail("wave player slot unreadable", true);
  if (s.expectedSlot && old != s.expectedSlot) return fail("wave player slot changed (not the expected value)", true);
  const int p0 = kern_.protection(s.gap, sizeof kBoot);
  if (p0 < 0) return fail("bootstrap gap protection unreadable", true);
  logf("native: using bootstrap window %#llx (protection %d)", (unsigned long long)s.gap, p0);
  if (!kern_.setProtection(s.gap, sizeof kBoot, 7) || kern_.protection(s.gap, sizeof kBoot) != 7) {
    kern_.setProtection(s.gap, sizeof kBoot, p0);
    // Seen right after a game start (live 2026-12-10: refused 24 s after the game appeared,
    // granted 5 min later): transient, so retry soon.
    return fail("no RWX for the bootstrap gap", true);
  }
  uint8_t img[sizeof kBoot];
  std::memcpy(img, kBoot, sizeof img);
  auto put = [&](unsigned off, uint64_t v) { std::memcpy(img + off, &v, 8); };
  put(kBootOld, old);
  put(kBootMmap, fnMmap);
  put(kBootError, fnErr);
  put(kBootBlk, block);
  put(kBootSize, s.size);
  uint8_t back[sizeof img] = {};
  if (!mem_.write(s.gap, img, sizeof img) || !mem_.read(s.gap, back, sizeof back) || std::memcmp(back, img, sizeof img)) {
    mem_.write(s.gap, zero, sizeof zero);
    kern_.setProtection(s.gap, sizeof kBoot, p0);
    return fail("bootstrap write failed", true);
  }

  // 3. one live swap; the first audio call maps the block (flag 2)
  // Before the write the bootstrap was never published to the slot, so undoing it is safe.
  auto undoUnpublished = [&](const char* msg) {
    mem_.write(s.gap, zero, sizeof zero);
    kern_.setProtection(s.gap, sizeof kBoot, p0);
    return fail(msg, true);
  };
  // Re-check right before the write: the slot may have changed since it was read above.
  uint64_t curSlot = 0;
  if (!mem_.read(s.slot, &curSlot, 8)) return undoUnpublished("wave player slot unreadable before the swap");
  if (curSlot != old) return undoUnpublished("wave player slot changed before the swap");
  // From here the slot may hold s.gap: the bootstrap is undone only once that is ruled out.
  const bool wrote = mem_.write(s.slot, &s.gap, 8);
  uint64_t after = 0;
  const bool readOk = mem_.read(s.slot, &after, 8);
  if (!wrote && readOk && after == old) return undoUnpublished("wave player slot write failed");
  if (!wrote || !readOk || after != s.gap) {
    if (readOk && after == s.gap) {
      // Our value is in the slot although the write reported failure: put the old value back.
      uint64_t back = 0;
      const bool restoredWrite = mem_.write(s.slot, &old, 8) && mem_.read(s.slot, &back, 8) && back == old;
      sleep(1);  // let a call that already read the slot finish
      uint32_t f = 0;
      const bool flagOk = mem_.read(s.gap + kBootFlag, &f, 4);
      if (restoredWrite && flagOk && f != 1) {
        mem_.write(s.gap, zero, sizeof zero);
        kern_.setProtection(s.gap, sizeof kBoot, p0);
      } else {
        logf("native: bootstrap left in place (flag %u%s, slot %s)", f, flagOk ? "" : " unreadable",
             restoredWrite ? "restored" : "not restored");
      }
      return fail("wave player slot write not confirmed", true);
    }
    // Unreadable, or another mod changed the slot (it may have chained to our bootstrap): leave it.
    logf("native: wave player slot changed or unreadable after swap; leaving bootstrap in place");
    return fail("wave player slot changed or unreadable after swap", true);
  }
  const double t0 = now();
  uint32_t flag = 0;
  while (now() - t0 < 5) {
    mem_.read(s.gap + kBootFlag, &flag, 4);
    if (flag == 2) break;
    sleep(0.002);
  }
  const double took = now() - t0;
  uint64_t s8 = 0;
  bool restored = false;
  if (mem_.read(s.slot, &s8, 8) && s8 == s.gap) restored = mem_.write(s.slot, &old, 8) && mem_.read(s.slot, &s8, 8) && s8 == old;

  // 4. cleanup once nothing can be on the bootstrap any more
  sleep(1);
  const bool flagOk = mem_.read(s.gap + kBootFlag, &flag, 4);
  uint64_t result = 0;
  uint32_t err = 0;
  mem_.read(s.gap + kBootResult, &result, 8);
  mem_.read(s.gap + kBootErr, &err, 4);
  if (restored && flagOk && flag != 1) {
    mem_.write(s.gap, zero, sizeof zero);
    kern_.setProtection(s.gap, sizeof kBoot, p0);
  } else {
    logf("native: bootstrap left in place (flag %u%s, slot %s)", flag, flagOk ? "" : " unreadable",
         restored ? "restored" : "changed by someone else");
  }
  if (flag == 0) return fail("no audio call reached the bootstrap in 5 s (game paused?)", true);
  // Only flag 2 means boot.s finished; flag 1 is still initializing, and an unreadable flag is unknown.
  if (!flagOk || flag != 2) return fail("bootstrap did not finish", true);
  logf("native: game's mmap returned %#llx (errno %u) after %.1f ms", (unsigned long long)result, err, took * 1000);
  if (result != block) return refused_ = true, fail("mmap in the game failed", false);
  bool setOk = false;
  if (!setRwx(kern_, "block", block, s.size, setOk)) return fail("block protection change failed", false);
  return block;
}

}  // namespace sr
