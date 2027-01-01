// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 ZackBeal
#include "game_memory.hpp"

#ifdef SR_PS5
#include <sys/types.h>  // must precede sysctl.h on FreeBSD
#include <sys/sysctl.h>
#include <sys/user.h>

#include <time.h>

#include <algorithm>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <utility>
#include <vector>

#include "../platform/platform.hpp"

// VI-Patch uses OnionHEN's onion_proc_copyin/out. Under elfldr + ps5-payload-sdk
// v0.50 the equivalent is kernel_proc_copyin/out from <ps5/kernel.h> (crt1.o):
//   int kernel_proc_copyin(pid_t pid, const void *buf, intptr_t addr, size_t len);
//   int kernel_proc_copyout(pid_t pid, intptr_t addr, void *buf, size_t len);
// They try mdbg first, then fall back to writing through the kernel's DMAP by
// physical page. (<ps5/mdbg.h> ships, but v0.50's crt does not link mdbg_*.)
// That fallback clamps each page chunk to `len` instead of `len - i`, so a
// multi-page copy can run past the buffer. We therefore never pass a range that
// crosses a 4 KiB boundary.
#include <ps5/kernel.h>
#include <ps5/mdbg.h>

#include "kernel_lock.hpp"

extern "C" int sceKernelGetAppInfo(int pid, void* info);

namespace sr {

std::mutex& kernelLock() {
  static std::mutex m;
  return m;
}

namespace {
KernelRwStats g_stats;  // under kernelLock()
}

KernelRwStats kernelRwStats() {
  std::lock_guard<std::mutex> lk(kernelLock());
  return g_stats;
}

namespace {

// Once a minute: which path game memory took (the pipe fallback is what can collide with other
// processes using the same primitive, e.g. VI-Patch).
void statsTick() {
  static time_t next = 0;
  timespec ts{};
  clock_gettime(CLOCK_MONOTONIC, &ts);
  if (ts.tv_sec < next) return;
  if (next) logf("kernel rw: %llu via mdbg, %llu via the pipe fallback, %llu failed", (unsigned long long)g_stats.mdbg,
                 (unsigned long long)g_stats.fallback, (unsigned long long)g_stats.failed);
  next = ts.tv_sec + 60;
}

// mdbg first (a system call, nothing shared), then the SDK's pipe fallback; serialized.
bool copyOut(pid_t pid, uint64_t a, void* d, size_t k) {
  std::lock_guard<std::mutex> lk(kernelLock());
  statsTick();
  if (mdbg_copyout(pid, static_cast<intptr_t>(a), d, k) == 0) return ++g_stats.mdbg, true;
  if (kernel_proc_copyout(pid, static_cast<intptr_t>(a), d, k) == 0) return ++g_stats.fallback, true;
  return ++g_stats.failed, false;
}
bool copyIn(pid_t pid, uint64_t a, const void* s, size_t k) {
  std::lock_guard<std::mutex> lk(kernelLock());
  if (mdbg_copyin(pid, s, static_cast<intptr_t>(a), k) == 0) return ++g_stats.mdbg, true;
  if (kernel_proc_copyin(pid, s, static_cast<intptr_t>(a), k) == 0) return ++g_stats.fallback, true;
  return ++g_stats.failed, false;
}
// mdbg only: probing code must never fall back to the kernel pipe's physical read (which may
// crash a console that refuses to read the game's execute-only code), and must not detach.
bool probeOut(pid_t pid, uint64_t a, void* d, size_t k) {
  std::lock_guard<std::mutex> lk(kernelLock());
  statsTick();
  if (mdbg_copyout(pid, static_cast<intptr_t>(a), d, k) == 0) return ++g_stats.mdbg, true;
  return ++g_stats.failed, false;
}

// Same approach as VI-Patch's title_of_pid: scan app info for a "XXXX00000" title id.
bool titleOfPid(pid_t pid, char out[16]) {
  uint8_t info[0x100] = {};
  if (sceKernelGetAppInfo(pid, info)) return false;
  for (size_t i = 0; i + 9 <= sizeof info; i++) {
    size_t k = 0;
    for (; k < 9; k++) {
      const uint8_t c = info[i + k];
      if (k < 4 ? (c < 'A' || c > 'Z') : (c < '0' || c > '9')) break;
    }
    if (k == 9) {
      std::memcpy(out, info + i, 9);
      out[9] = 0;
      return true;
    }
  }
  return false;
}

pid_t findTitle(const std::vector<std::string>& titleIds, std::string& matchedOut) {
  int mib[4] = {CTL_KERN, KERN_PROC, KERN_PROC_PROC, 0};
  size_t sz = 0;
  if (sysctl(mib, 4, nullptr, &sz, nullptr, 0)) return -1;
  std::vector<uint8_t> buf(sz);
  if (sysctl(mib, 4, buf.data(), &sz, nullptr, 0)) return -1;
  for (uint8_t* p = buf.data(); p < buf.data() + sz;) {
    auto* ki = reinterpret_cast<kinfo_proc*>(p);
    if (ki->ki_structsize <= 0) break;
    p += ki->ki_structsize;
    if (ki->ki_pid <= 0 || std::strncmp(ki->ki_comm, "eboot.bin", 9)) continue;
    char tid[16];
    if (!titleOfPid(ki->ki_pid, tid)) continue;
    for (const auto& want : titleIds) {
      if (want == tid) {
        matchedOut = tid;
        return ki->ki_pid;
      }
    }
  }
  return -1;
}

class Ps5GameMemory final : public GameMemory {
 public:
  explicit Ps5GameMemory(std::vector<std::string> titleIds) : targetTitleIds_(std::move(titleIds)) {}
  bool attach() override {
    std::string matched;
    const pid_t found = findTitle(targetTitleIds_, matched);
    if (found <= 0) {
      std::lock_guard<std::mutex> lk(idMu_);
      pid_ = -1;
      base_ = 0;
      matchedTitleId_.clear();
      loggedPid_ = -1;
      loggedBase_ = 0;
      loggedTitleId_.clear();
      return false;
    }
    // Asked of the kernel on every attach (no caching). PS5 PIDs advance monotonically, so a
    // reused PID is rare, and re-querying catches it whenever its load address differs.
    uint64_t b = 0;
    {
      std::lock_guard<std::mutex> lk(kernelLock());
      b = uint64_t(kernel_dynlib_mapbase_addr(found, 0));
    }
    if (!GameMemory::isPlausibleImageBase(b)) {
      std::lock_guard<std::mutex> lk(idMu_);
      pid_ = -1;
      base_ = 0;
      matchedTitleId_.clear();
      return false;
    }
    bool shouldLog = false;
    {
      std::lock_guard<std::mutex> lk(idMu_);
      shouldLog = int(found) != loggedPid_ || b != loggedBase_ || matched != loggedTitleId_;
      if (shouldLog) {
        loggedPid_ = int(found);
        loggedBase_ = b;
        loggedTitleId_ = matched;
      }
      pid_ = int(found);
      base_ = b;
      matchedTitleId_ = matched;
    }
    if (shouldLog)
      logf("game: %s pid %d, eboot loaded at %#llx", matched.c_str(), int(found), (unsigned long long)b);
    return true;
  }
  bool attached() const override {
    std::lock_guard<std::mutex> lk(idMu_);
    return pid_ > 0 && base_ != 0;
  }
  int pid() const override {
    std::lock_guard<std::mutex> lk(idMu_);
    return pid_;
  }
  uint64_t imageBase() const override {
    std::lock_guard<std::mutex> lk(idMu_);
    return base_;
  }
  std::string titleId() const override {
    std::lock_guard<std::mutex> lk(idMu_);
    return matchedTitleId_;
  }
  Identity identity() const override {
    std::lock_guard<std::mutex> lk(idMu_);
    return Identity{pid_, base_, matchedTitleId_};
  }
  bool read(uint64_t va, void* dst, size_t n) override {
    auto* d = static_cast<uint8_t*>(dst);
    return paged(va, n, [&](pid_t p, uint64_t a, size_t off, size_t k) { return copyOut(p, a, d + off, k); });
  }
  bool write(uint64_t va, const void* src, size_t n) override {
    auto* s = static_cast<const uint8_t*>(src);
    return paged(va, n, [&](pid_t p, uint64_t a, size_t off, size_t k) { return copyIn(p, a, s + off, k); });
  }
  bool probeCode(uint64_t va, void* dst, size_t n) override {
    // Snapshot the identity (pid and base together), like paged(), but a failed probe keeps it.
    const auto [p, b] = [this] {
      std::lock_guard<std::mutex> lk(idMu_);
      return std::pair<int, uint64_t>(pid_, base_);
    }();
    if (p <= 0 || b == 0) return false;
    auto* d = static_cast<uint8_t*>(dst);
    for (size_t off = 0; off < n;) {
      const uint64_t a = va + off;
      const size_t k = std::min<size_t>(n - off, 4096 - (a & 4095));
      if (!probeOut(pid_t(p), a, d + off, k)) return false;
      off += k;
    }
    return true;
  }

 private:
  template <typename F>
  bool paged(uint64_t va, size_t n, F&& op) {
    // One snapshot of the identity (pid and base together) for the whole range.
    const auto [p, b] = [this] {
      std::lock_guard<std::mutex> lk(idMu_);
      return std::pair<int, uint64_t>(pid_, base_);
    }();
    if (p <= 0 || b == 0) return false;
    for (size_t off = 0; off < n;) {
      const uint64_t a = va + off;
      const size_t k = std::min<size_t>(n - off, 4096 - (a & 4095));
      if (!op(pid_t(p), a, off, k)) {
        // Game exited (or address invalid): force re-attach, but only if this is still the
        // attachment we copied from, so an old failure can't clobber a newer attach().
        std::lock_guard<std::mutex> lk(idMu_);
        if (pid_ == p && base_ == b) {
          pid_ = -1;
          base_ = 0;
          matchedTitleId_.clear();
        }
        return false;
      }
      off += k;
    }
    return true;
  }

  std::vector<std::string> targetTitleIds_;
  mutable std::mutex idMu_;  // guards pid_, base_, the matched title id and the logged tuple together
  int pid_ = -1;
  uint64_t base_ = 0;
  std::string matchedTitleId_;
  int loggedPid_ = -1;      // attach() logs only when pid, base or title id changes
  uint64_t loggedBase_ = 0;
  std::string loggedTitleId_;
};

}  // namespace

std::unique_ptr<GameMemory> makePs5GameMemory(std::vector<std::string> titleIds) {
  return std::make_unique<Ps5GameMemory>(std::move(titleIds));
}

std::unique_ptr<GameMemory> makePs5GameMemory(const std::string& titleId) {
  return makePs5GameMemory(std::vector<std::string>{titleId});
}

}  // namespace sr

#else

namespace sr {
std::unique_ptr<GameMemory> makePs5GameMemory(std::vector<std::string>) { return nullptr; }
std::unique_ptr<GameMemory> makePs5GameMemory(const std::string&) { return nullptr; }
}  // namespace sr

#endif
