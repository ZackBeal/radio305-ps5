#include "game_memory.hpp"

#ifdef SR_PS5
#include <sys/types.h>  // must precede sysctl.h on FreeBSD
#include <sys/sysctl.h>
#include <sys/user.h>

#include <algorithm>
#include <cstdlib>
#include <cstring>
#include <vector>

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

extern "C" int sceKernelGetAppInfo(int pid, void* info);

namespace sr {
namespace {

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

pid_t findTitle(const std::string& titleId) {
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
    if (titleOfPid(ki->ki_pid, tid) && titleId == tid) return ki->ki_pid;
  }
  return -1;
}

class Ps5GameMemory final : public GameMemory {
 public:
  explicit Ps5GameMemory(std::string titleId) : titleId_(std::move(titleId)) {}
  bool attach() override {
    pid_ = findTitle(titleId_);
    return pid_ > 0;
  }
  bool attached() const override { return pid_ > 0; }
  bool read(uint64_t va, void* dst, size_t n) override {
    auto* d = static_cast<uint8_t*>(dst);
    return paged(va, n, [&](uint64_t a, size_t off, size_t k) {
      return kernel_proc_copyout(pid_, static_cast<intptr_t>(a), d + off, k) == 0;
    });
  }
  bool write(uint64_t va, const void* src, size_t n) override {
    auto* s = static_cast<const uint8_t*>(src);
    return paged(va, n, [&](uint64_t a, size_t off, size_t k) {
      return kernel_proc_copyin(pid_, s + off, static_cast<intptr_t>(a), k) == 0;
    });
  }

 private:
  template <typename F>
  bool paged(uint64_t va, size_t n, F&& op) {
    if (pid_ <= 0) return false;
    for (size_t off = 0; off < n;) {
      const uint64_t a = va + off;
      const size_t k = std::min<size_t>(n - off, 4096 - (a & 4095));
      if (!op(a, off, k)) {
        pid_ = -1;  // game exited (or address invalid): force re-attach
        return false;
      }
      off += k;
    }
    return true;
  }

  std::string titleId_;
  pid_t pid_ = -1;
};

}  // namespace

std::unique_ptr<GameMemory> makePs5GameMemory(const std::string& titleId) {
  return std::make_unique<Ps5GameMemory>(titleId);
}

}  // namespace sr

#else

namespace sr {
std::unique_ptr<GameMemory> makePs5GameMemory(const std::string&) { return nullptr; }
}  // namespace sr

#endif
