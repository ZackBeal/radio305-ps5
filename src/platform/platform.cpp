// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 ZackBeal
#include "platform.hpp"

#include <dirent.h>
#include <fcntl.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <ctime>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <mutex>
#include <sstream>
#include <string_view>
#include <thread>
#include <vector>

#ifdef SR_PS5
// Commonly used shape in PS5 homebrew; verify against your SDK version.
extern "C" {
typedef struct {
  char unused[45];
  char message[3075];
} notify_request_t;
int sceKernelSendNotificationRequest(int, notify_request_t*, size_t, int);
}
#endif

namespace sr {

std::atomic<int> gLogLevelAtomic{int(LogLevel::Info)};
std::atomic<uint64_t> gDebugUntilMs{0};
std::atomic<uint64_t> gCoarseNowMs{0};
std::atomic<int> gRingLevelAtomic{static_cast<int>(LogLevel::Debug)};
thread_local uint32_t gThrottleSuppressed = 0;
thread_local uint32_t gThrottleWindowMs = 0;

namespace {

// Diagnostic ring: the last kRingEntries lines (each truncated to kRingEntryBytes),
// kept in memory only. Zero heap allocations, ~80 KiB of BSS.
constexpr size_t kRingEntries = 512;
constexpr size_t kRingEntryBytes = 160;
// One pending incident dump, copied under the ring lock and written later by the
// quit-watcher thread. The ring part is capped so the header and vitals always fit.
constexpr size_t kDumpBytes = 32 * 1024;
constexpr size_t kDumpReserveBytes = 1024;
constexpr size_t kDumpTagMax = 64;
constexpr size_t kDumpVitalsMax = 512;
constexpr uint32_t kMaxDumpsPerRun = 3;
constexpr size_t kRetainedIncidents = 5;
constexpr size_t kDebugFileMax = 256;
constexpr int64_t kDebugTtlMinS = 60;
constexpr int64_t kDebugTtlMaxS = 1800;

struct RingEntry {
  char text[kRingEntryBytes];
};
static_assert(sizeof(RingEntry) == kRingEntryBytes, "ring entry must be 160 bytes");

// Guards the ring and the dump buffer. Held only for memcpy-sized work: no disk
// I/O and no logging while it is taken.
std::mutex gRingMu;
RingEntry gRing[kRingEntries];
size_t gRingHead = 0;   // next slot to write
size_t gRingCount = 0;  // filled slots (<= kRingEntries)
char gDump[kDumpBytes];
size_t gDumpLen = 0;
std::atomic<bool> gDumpPending{false};  // gDump holds a dump waiting for the flush
std::atomic<bool> gDumpBusy{false};     // the flush is writing gDump: no request may touch it
uint32_t gDumpPendingSeq = 0;
// Monotonic per-process dump sequence, kept across resetIncidentDumpStateForTest
// so a test that clears the per-run cap never overwrites an earlier dump file.
uint32_t gDumpSeqNext = 0;
std::atomic<uint32_t> gDumpAccepted{0};
std::atomic<uint32_t> gDumpDropped{0};
std::atomic<uint32_t> gDumpWritten{0};
std::atomic<uint32_t> gDumpFailed{0};

// The run tag: up to 8 ASCII letters or digits, packed one byte each (0 = unset),
// so reading it on every line is a single relaxed load.
std::atomic<uint64_t> gRunTokenBits{0};

// SPSC sink log ring: fixed 64 entries, each with a 320-byte message (up to 319
// chars, or 316 + "..."), the level and the enqueue-time monotonic timestamp.
constexpr size_t kSinkLogMsgBytes = 320;
constexpr uint32_t kSinkLogMask = uint32_t(kSinkLogCapacity - 1);
constexpr uint64_t kSinkLogDropWarnCooldownMs = 5000;
static_assert(kSinkLogCapacity == 64 && (kSinkLogCapacity & (kSinkLogCapacity - 1)) == 0,
              "sink log ring must be a 64-entry power of two");

struct SinkLogEntry {
  char msg[kSinkLogMsgBytes];
  uint64_t enqueueMs;
  uint8_t level;
};

SinkLogEntry gSinkLogRing[kSinkLogCapacity];
std::atomic<uint32_t> gSinkLogHead{0};
std::atomic<uint32_t> gSinkLogTail{0};
std::atomic<uint64_t> gSinkLogDropped{0};
std::atomic<std::thread::id> gSinkLogProducer{std::thread::id{}};
thread_local bool tSinkLogProducer = false;
// Consumer-only state (flushSinkLogs runs on the quit-watcher, then on main once
// the quit-watcher has been joined).
uint64_t gSinkLogDropReported = 0;
uint64_t gSinkLogLastDropWarnMs = 0;

char severityChar(LogLevel l) {
  switch (l) {
    case LogLevel::Err: return 'E';
    case LogLevel::Warn: return 'W';
    case LogLevel::Info: return 'I';
    case LogLevel::Debug: return 'D';
  }
  return 'I';
}

// Copies the run tag into out (NUL-terminated, at most 9 bytes); returns its length.
size_t runTag(char out[9]) {
  const uint64_t bits = gRunTokenBits.load(std::memory_order_relaxed);
  size_t n = 0;
  for (; n < 8; ++n) {
    const unsigned char c = static_cast<unsigned char>((bits >> (8 * n)) & 0xffu);
    if (c == 0) break;
    out[n] = static_cast<char>(c);
  }
  out[n] = '\0';
  return n;
}

// Opens the log file 0600, refusing to follow a symlink. Returns nullptr on
// failure (the caller then logs to stderr only).
FILE* openLogFile(const std::string& path) {
  const int fd = ::open(path.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_NOFOLLOW, 0600);
  if (fd < 0) return nullptr;
  (void)::fchmod(fd, 0600);  // best effort: legacy log files may predate the 0600 mode
  FILE* f = ::fdopen(fd, "w");
  if (!f) ::close(fd);
  return f;
}

// First line of every log file: the UTC wall clock at that monotonic stamp, so
// a log can be lined up with the outside world. Returns the bytes written.
long writeAnchor(FILE* f) {
  const time_t t = std::time(nullptr);
  std::tm utc{};
  if (!gmtime_r(&t, &utc)) return 0;
  char iso[32] = {};
  std::strftime(iso, sizeof iso, "%Y-%m-%dT%H:%M:%SZ", &utc);
  const uint64_t now = monotonicNowMs();
  const int n = std::fprintf(f, "# log opened: wall-clock UTC %s mono=[%llu.%03llu]\n", iso,
                             static_cast<unsigned long long>(now / 1000u),
                             static_cast<unsigned long long>(now % 1000u));
  return n > 0 ? n : 0;
}

// Appends one line to the ring (control bytes become spaces). Takes gRingMu.
void ringAppend(const char* text) {
  std::lock_guard<std::mutex> l(gRingMu);
  RingEntry& e = gRing[gRingHead];
  size_t i = 0;
  for (; i + 1 < kRingEntryBytes && text[i] != '\0'; ++i) {
    const unsigned char c = static_cast<unsigned char>(text[i]);
    e.text[i] = (c < 0x20 || c == 0x7f) ? ' ' : static_cast<char>(c);
  }
  e.text[i] = '\0';
  gRingHead = (gRingHead + 1) % kRingEntries;
  if (gRingCount < kRingEntries) ++gRingCount;
}

// Dump helpers. Caller holds gRingMu. Both stop before the buffer is full.
size_t dumpRaw(size_t pos, const char* s) {
  while (*s != '\0' && pos + 1 < kDumpBytes) gDump[pos++] = *s++;
  return pos;
}

// User-supplied text: control bytes become spaces and the length is capped.
size_t dumpClean(size_t pos, const char* s, size_t maxLen) {
  if (!s) return pos;
  for (size_t i = 0; i < maxLen && s[i] != '\0' && pos + 1 < kDumpBytes; ++i) {
    const unsigned char c = static_cast<unsigned char>(s[i]);
    gDump[pos++] = (c < 0x20 || c == 0x7f) ? ' ' : static_cast<char>(c);
  }
  return pos;
}

// Index of the ring slot `back` entries before the newest (0 = newest).
size_t ringIndexBack(size_t back) { return (gRingHead + kRingEntries - 1 - back) % kRingEntries; }

// Writes <dir>/<name> through a temp file (O_NOFOLLOW, then rename): a reader sees
// the old file or the complete new one. Returns the final name in `name`.
bool writeIncident(const std::string& dataDir, uint32_t seq, const char* data, size_t len, std::string& name) {
  if (!ensureDir(dataDir.c_str())) return false;
  const std::string dir = dataDir + "/incidents";
  if (!ensureDir(dir.c_str())) return false;
  char rt[9] = {};
  const size_t rl = runTag(rt);
  char file[96] = {};
  std::snprintf(file, sizeof file, "incident-%s-%u.txt", rl > 0 ? rt : "none", static_cast<unsigned>(seq));
  name = file;
  const std::string path = dir + "/" + name;
  const std::string tmp = path + ".tmp";
  const int fd = ::open(tmp.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_NOFOLLOW | O_CLOEXEC, 0600);
  if (fd < 0) return false;
  bool ok = true;
  size_t off = 0;
  while (off < len) {
    const ssize_t w = ::write(fd, data + off, len - off);
    if (w < 0) {
      if (errno == EINTR) continue;
      ok = false;
      break;
    }
    if (w == 0) {
      ok = false;
      break;
    }
    off += size_t(w);
  }
  if (ok) {
    while (::fsync(fd) != 0) {
      if (errno == EINTR) continue;
      ok = false;
      break;
    }
  }
  if (::close(fd) != 0) ok = false;
  if (ok && ::rename(tmp.c_str(), path.c_str()) != 0) ok = false;
  if (!ok) {
    ::unlink(tmp.c_str());
    return false;
  }
  return true;
}

// Keeps the newest kRetainedIncidents "incident-*.txt" files (by mtime, then by
// numeric sequence suffix, then by name) and removes stale "incident-*.txt.tmp"
// files left behind by an earlier SIGKILL.
void pruneIncidents(const std::string& dir) {
  DIR* d = ::opendir(dir.c_str());
  if (!d) return;
  struct Found {
    std::string name;
    time_t mtime;
    long seq;
  };
  std::vector<Found> files;
  while (const dirent* e = ::readdir(d)) {
    const std::string n = e->d_name;
    if (n.rfind("incident-", 0) != 0) continue;
    if (n.size() > 8 && n.compare(n.size() - 8, 8, ".txt.tmp") == 0) {
      const std::string tmp = dir + "/" + n;
      struct stat st {};
      if (::lstat(tmp.c_str(), &st) == 0 && S_ISREG(st.st_mode)) ::unlink(tmp.c_str());
      continue;
    }
    if (n.size() < 4 || n.compare(n.size() - 4, 4, ".txt") != 0) continue;
    struct stat st {};
    if (::lstat((dir + "/" + n).c_str(), &st) != 0 || !S_ISREG(st.st_mode)) continue;
    long seq = 0;
    const size_t dash = n.rfind('-');
    if (dash != std::string::npos && dash + 1 < n.size() - 4) {
      const std::string digits = n.substr(dash + 1, n.size() - 4 - dash - 1);
      char* end = nullptr;
      const long v = std::strtol(digits.c_str(), &end, 10);
      if (end && *end == '\0') seq = v;
    }
    files.push_back({n, st.st_mtime, seq});
  }
  ::closedir(d);
  if (files.size() <= kRetainedIncidents) return;
  std::sort(files.begin(), files.end(), [](const Found& a, const Found& b) {
    if (a.mtime != b.mtime) return a.mtime < b.mtime;
    if (a.seq != b.seq) return a.seq < b.seq;
    return a.name < b.name;
  });
  for (size_t i = 0; i + kRetainedIncidents < files.size(); ++i)
    ::unlink((dir + "/" + files[i].name).c_str());
}

// Writes one already-formatted message with its timestamp into the file/stderr
// and ring. Caller has checked that toSinks or capture is true. `now` is the
// monotonic time in ms (the enqueue time for queued sink logs).
void writeLogLine(bool toSinks, bool capture, LogLevel level, uint64_t now, const char* msg) {
  // stderr (klog under elfldr, if it redirects) and <kDataDir>/radio305.log, which can be
  // fetched over FTP. At each start the previous run's log moves to radio305.log.1 (so a
  // restart never destroys the evidence of what happened before it); past kMaxLog the current one
  // moves there too (one old copy kept), so a session of days can't fill the disk.
  static constexpr long kMaxLog = 4L << 20;
  static std::mutex mu;
  static const std::string path = std::string(kDataDir) + "/radio305.log";
  struct SinkState {
    FILE* file = nullptr;
    long size = 0;
    bool opened = false;
  };
  static SinkState sink;

  const unsigned long long sec = static_cast<unsigned long long>(now / 1000u);
  const unsigned long long msec = static_cast<unsigned long long>(now % 1000u);
  const char sev = severityChar(level);
  char rtag[9] = {};
  const bool hasRun = runTag(rtag) > 0;
  // [sec.ms][E] run=<token8> msg (the run field is omitted when unset).
  char line[1200];
  int lineLen = 0;
  if (hasRun)
    lineLen = std::snprintf(line, sizeof line, "[%llu.%03llu][%c] run=%s %s", sec, msec, sev, rtag,
                            msg);
  else
    lineLen = std::snprintf(line, sizeof line, "[%llu.%03llu][%c] %s", sec, msec, sev, msg);
  if (lineLen < 0) {
    line[0] = '\0';
    lineLen = 0;
  } else if (size_t(lineLen) >= sizeof line) {
    lineLen = int(sizeof line - 1);
  }

  if (toSinks) {
    std::lock_guard<std::mutex> l(mu);
    if (!sink.opened) {
      sink.opened = true;
      ensureDir(kDataDir);
      std::rename(path.c_str(), (path + ".1").c_str());  // (no previous log: nothing happens)
      (void)::chmod((path + ".1").c_str(), 0600);
      sink.file = openLogFile(path);
      if (sink.file) sink.size = writeAnchor(sink.file);
    }
    std::fprintf(stderr, "[radio305] %s\n", line);
    if (sink.file && sink.size > kMaxLog) {
      std::fclose(sink.file);
      std::rename(path.c_str(), (path + ".1").c_str());
      (void)::chmod((path + ".1").c_str(), 0600);
      sink.file = openLogFile(path);
      sink.size = sink.file ? writeAnchor(sink.file) : 0;
    }
    if (sink.file) {
      const int written = std::fprintf(sink.file, "%s\n", line);
      if (written > 0) sink.size += written;
      std::fflush(sink.file);
    }
  }
  if (capture) ringAppend(line);
}

// Formats a gated log call (with the per-thread throttle tail) and writes it
// with the current monotonic time.
void emitLine(bool toSinks, bool capture, LogLevel level, const char* fmt, va_list ap) {
  const uint32_t suppressed = gThrottleSuppressed;
  const uint32_t windowMs = gThrottleWindowMs;
  gThrottleSuppressed = 0;

  // Format the suppression tail first so the content budget can reserve room
  // for it: the "[+N suppressed in Ts]" suffix must always survive the cap.
  char tail[48] = {};
  size_t tailLen = 0;
  if (suppressed > 0) {
    const int sn = std::snprintf(tail, sizeof tail, " [+%u suppressed in %us]", suppressed,
                                 (windowMs + 999u) / 1000u);
    if (sn > 0 && size_t(sn) < sizeof tail)
      tailLen = size_t(sn);
    else
      tail[0] = '\0';
  }

  char msg[1024];
  // 1023 bytes of line (1024 minus NUL) split into content + optional "..." +
  // tail; with no tail contentCap is 1020 and the marker sits at 1020..1022.
  const size_t budget = sizeof(msg) - 1 - tailLen;
  const size_t contentCap = budget > 3 ? budget - 3 : 0;
  const int n = std::vsnprintf(msg, contentCap + 1, fmt, ap);
  size_t len = 0;
  if (n < 0) {
    msg[0] = '\0';
  } else if (size_t(n) > contentCap) {
    msg[contentCap] = '.';
    msg[contentCap + 1] = '.';
    msg[contentCap + 2] = '.';
    len = contentCap + 3;
  } else {
    len = size_t(n);
  }
  if (tailLen > 0) {
    std::memcpy(msg + len, tail, tailLen);
    len += tailLen;
  }
  msg[len] = '\0';

  writeLogLine(toSinks, capture, level, monotonicNowMs(), msg);
}

}  // namespace

uint64_t monotonicNowMs() {
  timespec ts{};
  clock_gettime(CLOCK_MONOTONIC, &ts);
  return uint64_t(ts.tv_sec) * 1000u + uint64_t(ts.tv_nsec) / 1000000u;
}

void setLogRunToken(std::string_view token) {
  uint64_t bits = 0;
  const size_t n = std::min<size_t>(token.size(), 8);
  for (size_t i = 0; i < n; ++i) {
    const unsigned char c = static_cast<unsigned char>(token[i]);
    const bool safe = (c >= '0' && c <= '9') || (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
                      c == '-' || c == '_' || c == '.';
    if (!safe) break;  // the tag is also part of a file name and of log lines
    bits |= uint64_t(c) << (8 * i);
  }
  gRunTokenBits.store(bits, std::memory_order_relaxed);
}

bool throttleOpen(ThrottleSlot& slot, uint32_t cooldownMs) {
  const uint64_t now = monotonicNowMs();
  uint64_t last = slot.lastEmitMs.load(std::memory_order_relaxed);
  for (;;) {
    if (last != 0 && now - last < cooldownMs) {
      slot.suppressed.fetch_add(1, std::memory_order_relaxed);
      return false;
    }
    if (slot.lastEmitMs.compare_exchange_weak(last, now, std::memory_order_relaxed)) break;
  }
  gThrottleSuppressed = slot.suppressed.exchange(0, std::memory_order_relaxed);
  gThrottleWindowMs = cooldownMs;
  return true;
}

void logf(const char* fmt, ...) {
  // Legacy logf is intentionally not level-filtered: existing call sites emit
  // warnings/errors through it, so it must always reach the log. It is an Info
  // line for the ring.
  va_list ap;
  va_start(ap, fmt);
  logfBodyV(LogLevel::Info, fmt, ap);
  va_end(ap);
}

void logfBody(LogLevel level, const char* fmt, ...) {
  va_list ap;
  va_start(ap, fmt);
  logfBodyV(level, fmt, ap);
  va_end(ap);
}

void logfBodyV(LogLevel level, const char* fmt, va_list ap) {
  // Legacy direct entry: emit unconditionally (the old contract before the
  // gated logfLevel() path) and capture into the ring when its level allows.
  emitLine(true, shouldCapture(level), level, fmt, ap);
}

void logfLevel(LogLevel level, const char* fmt, ...) {
  const bool toSinks = shouldEmit(level);
  const bool capture = shouldCapture(level);
  if (!toSinks && !capture) {
    gThrottleSuppressed = 0;  // consume the hand-off so it cannot leak into the next line
    return;
  }
  va_list ap;
  va_start(ap, fmt);
  emitLine(toSinks, capture, level, fmt, ap);
  va_end(ap);
}

void bindSinkLogProducerThread() {
  const std::thread::id self = std::this_thread::get_id();
  std::thread::id expected{};
  if (gSinkLogProducer.compare_exchange_strong(expected, self, std::memory_order_acq_rel) ||
      expected == self) {
    tSinkLogProducer = true;
  } else {
    tSinkLogProducer = false;  // another thread owns the SPSC producer slot
  }
}

void unbindSinkLogProducerThread() {
  tSinkLogProducer = false;
  const std::thread::id self = std::this_thread::get_id();
  std::thread::id expected = self;
  gSinkLogProducer.compare_exchange_strong(expected, std::thread::id{}, std::memory_order_acq_rel);
}

void logSinkAsync(LogLevel level, const char* fmt, ...) {
  if (!fmt) return;
  if (!shouldEmit(level) && !shouldCapture(level)) return;
  va_list ap;
  va_start(ap, fmt);
  char msg[kSinkLogMsgBytes];
  const int n = std::vsnprintf(msg, sizeof msg, fmt, ap);
  va_end(ap);
  const size_t contentCap = kSinkLogMsgBytes - 1;
  if (n < 0) {
    msg[0] = '\0';
  } else if (size_t(n) > contentCap) {
    msg[contentCap - 3] = '.';
    msg[contentCap - 2] = '.';
    msg[contentCap - 1] = '.';
    msg[contentCap] = '\0';
  }
  if (!tSinkLogProducer) {
    // Any other thread (startup, art, settings): synchronous fallback so the
    // SPSC single-producer invariant is never violated.
    const bool toSinks = shouldEmit(level);
    const bool capture = shouldCapture(level);
    if (toSinks || capture) writeLogLine(toSinks, capture, level, monotonicNowMs(), msg);
    return;
  }
  const uint32_t head = gSinkLogHead.load(std::memory_order_relaxed);
  const uint32_t tail = gSinkLogTail.load(std::memory_order_acquire);
  if (head - tail >= uint32_t(kSinkLogCapacity)) {
    gSinkLogDropped.fetch_add(1, std::memory_order_relaxed);
    return;
  }
  SinkLogEntry& e = gSinkLogRing[head & kSinkLogMask];
  std::memcpy(e.msg, msg, sizeof msg);
  e.enqueueMs = monotonicNowMs();
  e.level = static_cast<uint8_t>(level);
  gSinkLogHead.store(head + 1, std::memory_order_release);
}

size_t flushSinkLogs(size_t maxBatch) {
  size_t drained = 0;
  uint32_t tail = gSinkLogTail.load(std::memory_order_relaxed);
  const uint32_t head = gSinkLogHead.load(std::memory_order_acquire);
  while (drained < maxBatch && tail != head) {
    const SinkLogEntry& e = gSinkLogRing[tail & kSinkLogMask];
    const LogLevel level = static_cast<LogLevel>(e.level);
    const bool toSinks = shouldEmit(level);
    const bool capture = shouldCapture(level);
    if (toSinks || capture) writeLogLine(toSinks, capture, level, e.enqueueMs, e.msg);
    ++tail;
    ++drained;
  }
  if (drained > 0) gSinkLogTail.store(tail, std::memory_order_release);

  const uint64_t dropped = gSinkLogDropped.load(std::memory_order_relaxed);
  if (dropped > gSinkLogDropReported) {
    const uint64_t now = monotonicNowMs();
    if (gSinkLogLastDropWarnMs == 0 || now - gSinkLogLastDropWarnMs >= kSinkLogDropWarnCooldownMs) {
      const uint64_t delta = dropped - gSinkLogDropReported;
      gSinkLogDropReported = dropped;
      gSinkLogLastDropWarnMs = now;
      if (shouldEmit(LogLevel::Warn) || shouldCapture(LogLevel::Warn))
        logfLevel(LogLevel::Warn, "sink log: dropped %llu message(s) (queue full)",
                  static_cast<unsigned long long>(delta));
    }
  }
  return drained;
}

uint64_t sinkLogDroppedCount() { return gSinkLogDropped.load(std::memory_order_relaxed); }

void resetSinkLogForTest() {
  gSinkLogHead.store(0, std::memory_order_relaxed);
  gSinkLogTail.store(0, std::memory_order_relaxed);
  gSinkLogDropped.store(0, std::memory_order_relaxed);
  gSinkLogDropReported = 0;
  gSinkLogLastDropWarnMs = 0;
}

void recordRingVitals(const char* line) {
  if (!line) return;
  const uint64_t now = monotonicNowMs();
  char entry[kRingEntryBytes];
  std::snprintf(entry, sizeof entry, "[%llu.%03llu] V %s", static_cast<unsigned long long>(now / 1000u),
                static_cast<unsigned long long>(now % 1000u), line);
  ringAppend(entry);
}

bool requestIncidentDump(const char* tag, const char* hangId, const char* vitalsSummary) {
  std::lock_guard<std::mutex> l(gRingMu);
  // Over the per-run cap, or a dump still pending or being written: count it and
  // return. Nothing here logs or touches the disk, so no recursive trigger.
  if (gDumpAccepted.load(std::memory_order_relaxed) >= kMaxDumpsPerRun || gDumpPending || gDumpBusy) {
    gDumpDropped.fetch_add(1, std::memory_order_relaxed);
    return false;
  }
  // Pass 1: how many of the newest ring lines fit in the ring budget.
  const size_t ringBudget = kDumpBytes - kDumpReserveBytes;
  size_t fit = 0;
  size_t used = 0;
  for (; fit < gRingCount; ++fit) {
    const size_t len = std::strlen(gRing[ringIndexBack(fit)].text) + 1;  // + newline
    if (used + len > ringBudget) break;
    used += len;
  }
  const uint32_t seq = ++gDumpSeqNext;
  char rt[9] = {};
  const bool hasRun = runTag(rt) > 0;
  char head[160] = {};
  std::snprintf(head, sizeof head, "radio305 incident dump run=%s seq=%u ring_lines=%zu\n",
                hasRun ? rt : "none", static_cast<unsigned>(seq), fit);
  size_t pos = 0;
  pos = dumpRaw(pos, head);
  pos = dumpRaw(pos, "tag=");
  pos = dumpClean(pos, tag, kDumpTagMax);
  pos = dumpRaw(pos, " hang=");
  pos = dumpClean(pos, hangId, kDumpTagMax);
  pos = dumpRaw(pos, "\nvitals: ");
  pos = dumpClean(pos, vitalsSummary, kDumpVitalsMax);
  pos = dumpRaw(pos, "\n");
  // Pass 2: the fitted lines, oldest first.
  for (size_t j = fit; j-- > 0;) {
    pos = dumpRaw(pos, gRing[ringIndexBack(j)].text);
    pos = dumpRaw(pos, "\n");
  }
  gDumpLen = pos;
  gDumpPendingSeq = seq;
  gDumpPending = true;
  gDumpAccepted.fetch_add(1, std::memory_order_relaxed);
  return true;
}

bool flushPendingIncidentDump(const std::string& dataDir) {
  uint32_t seq = 0;
  size_t len = 0;
  {
    std::lock_guard<std::mutex> l(gRingMu);
    if (!gDumpPending) return false;
    gDumpPending = false;
    gDumpBusy = true;  // gDump stays put until the write below is done
    seq = gDumpPendingSeq;
    len = gDumpLen;
  }
  std::string name;
  const bool ok = writeIncident(dataDir, seq, gDump, len, name);
  if (ok) {
    pruneIncidents(dataDir + "/incidents");
  }
  {
    std::lock_guard<std::mutex> l(gRingMu);
    gDumpBusy = false;
  }
  if (ok) {
    gDumpWritten.fetch_add(1, std::memory_order_relaxed);
    logInfo("incident: wrote incidents/%s (%zu bytes)", name.c_str(), len);
  } else {
    gDumpFailed.fetch_add(1, std::memory_order_relaxed);
    logWarn("incident: cannot write incident %u under %s", static_cast<unsigned>(seq), dataDir.c_str());
  }
  return ok;
}

void resetIncidentDumpStateForTest() {
  std::lock_guard<std::mutex> l(gRingMu);
  gDumpPending = false;
  gDumpBusy = false;
  gDumpLen = 0;
  gDumpPendingSeq = 0;
  gDumpAccepted.store(0, std::memory_order_relaxed);
  gDumpDropped.store(0, std::memory_order_relaxed);
  gDumpWritten.store(0, std::memory_order_relaxed);
  gDumpFailed.store(0, std::memory_order_relaxed);
}

IncidentStats incidentStats() {
  IncidentStats s;
  s.accepted = gDumpAccepted.load(std::memory_order_relaxed);
  s.dropped = gDumpDropped.load(std::memory_order_relaxed);
  s.written = gDumpWritten.load(std::memory_order_relaxed);
  s.failed = gDumpFailed.load(std::memory_order_relaxed);
  return s;
}

void tickDebugTtl(uint64_t nowMs) {
  gCoarseNowMs.store(nowMs, std::memory_order_relaxed);
  uint64_t until = gDebugUntilMs.load(std::memory_order_relaxed);
  // CAS, so an expiry racing a fresh debug.txt never clears the new window.
  if (until != 0 && nowMs >= until && gDebugUntilMs.compare_exchange_strong(until, 0)) {
    logInfo("debug: verbose logging ended (debug.txt window)");
  }
}

void pollDebugTtlFile(const std::string& path, uint64_t nowMs) {
  gCoarseNowMs.store(nowMs, std::memory_order_relaxed);
  const int fd = ::open(path.c_str(), O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC);
  if (fd < 0) {
    if (errno == ENOENT) return;
    // A symlink or an entry we cannot open: remove it so it is not retried every second.
    ::unlink(path.c_str());
    logWarn("debug: ignored debug.txt (cannot open it)");
    return;
  }
  struct stat st {};
  const bool regular = ::fstat(fd, &st) == 0 && S_ISREG(st.st_mode);
  char buf[kDebugFileMax + 1];
  size_t n = 0;
  bool readOk = regular;
  while (regular && n < sizeof buf) {
    const ssize_t r = ::read(fd, buf + n, sizeof buf - n);
    if (r < 0) {
      if (errno == EINTR) continue;
      readOk = false;
      break;
    }
    if (r == 0) break;
    n += size_t(r);
  }
  ::close(fd);
  // One-shot: the file must be gone before anything below parses or applies it. If it cannot
  // be removed (a non-removable file would otherwise extend the debug window every second),
  // ignore it and do not arm the TTL.
  if (::unlink(path.c_str()) != 0) {
    const int err = errno;
    SR_LOGT(LogLevel::Warn, 60000, "debug: ignored debug.txt (cannot remove it: %s)", std::strerror(err));
    return;
  }
  if (!regular || !readOk) {
    logWarn("debug: ignored debug.txt (not a readable regular file)");
    return;
  }
  if (n > kDebugFileMax) {
    logWarn("debug: ignored debug.txt (over %zu bytes)", kDebugFileMax);
    return;
  }
  std::string_view v(buf, n);
  while (!v.empty() && (v.front() == ' ' || v.front() == '\t' || v.front() == '\r' || v.front() == '\n'))
    v.remove_prefix(1);
  while (!v.empty() && (v.back() == ' ' || v.back() == '\t' || v.back() == '\r' || v.back() == '\n'))
    v.remove_suffix(1);
  if (v.substr(0, 4) != "ttl=") {
    logWarn("debug: ignored debug.txt (expected ttl=<seconds>)");
    return;
  }
  v.remove_prefix(4);
  if (v.empty() || v.size() > 9) {
    logWarn("debug: ignored debug.txt (malformed ttl)");
    return;
  }
  int64_t ttl = 0;
  for (const char c : v) {
    if (c < '0' || c > '9') {
      logWarn("debug: ignored debug.txt (malformed ttl)");
      return;
    }
    ttl = ttl * 10 + (c - '0');
  }
  ttl = std::clamp(ttl, kDebugTtlMinS, kDebugTtlMaxS);
  gDebugUntilMs.store(nowMs + uint64_t(ttl) * 1000u, std::memory_order_relaxed);
  logInfo("debug: verbose logging for %lld s (debug.txt)", static_cast<long long>(ttl));
}

int sampleProcResources(int64_t& rssKb, int& openFds) {
  rssKb = -1;
  openFds = -1;
#if defined(__linux__)
  {
    const int fd = ::open("/proc/self/status", O_RDONLY | O_CLOEXEC);
    if (fd >= 0) {
      char buf[4096];
      const ssize_t r = ::read(fd, buf, sizeof buf - 1);
      ::close(fd);
      if (r > 0) {
        buf[r] = '\0';
        const char* p = std::strstr(buf, "VmRSS:");
        if (p) rssKb = std::strtoll(p + 6, nullptr, 10);
      }
    }
  }
  {
    DIR* d = ::opendir("/proc/self/fd");
    if (d) {
      int n = 0;
      while (const dirent* e = ::readdir(d)) {
        if (e->d_name[0] != '.') ++n;  // skips "." and ".."
      }
      ::closedir(d);
      openFds = n - 1;  // the descriptor opendir() just took is in the listing too
    }
  }
#endif
  if (rssKb < 0) {
    // Fallback (no /proc, e.g. the PS5): the peak RSS, in kB on FreeBSD and Linux.
    struct rusage ru {};
    if (::getrusage(RUSAGE_SELF, &ru) == 0) rssKb = int64_t(ru.ru_maxrss);
  }
  return (rssKb >= 0 || openFds >= 0) ? 0 : -1;
}

void notify(const std::string& msg) {
#ifdef SR_PS5
  notify_request_t req{};
  std::snprintf(req.message, sizeof(req.message), "%s", msg.c_str());
  sceKernelSendNotificationRequest(0, &req, sizeof(req), 0);
#endif
  logf("notify: %s", msg.c_str());
}

bool ensureDir(const char* path) {
  return mkdir(path, 0700) == 0 || errno == EEXIST;
}

bool readFile(const std::string& path, std::string& out) {
  std::ifstream f(path, std::ios::binary);
  if (!f) return false;
  std::ostringstream ss;
  ss << f.rdbuf();
  out = ss.str();
  return true;
}

bool writeFilePrivate(const std::string& path, const std::string& data) {
  const std::string tmp = path + ".tmp";
  const int fd = open(tmp.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0600);
  if (fd < 0) return false;
  bool ok = true;
  size_t off = 0;
  while (off < data.size()) {
    const ssize_t w = write(fd, data.data() + off, data.size() - off);
    if (w < 0) {
      if (errno == EINTR) continue;
      ok = false;
      break;
    }
    if (w == 0) {
      ok = false;
      break;
    }
    off += size_t(w);
  }
  if (ok) {
    while (fsync(fd) != 0) {
      if (errno == EINTR) continue;
      ok = false;
      break;
    }
  }
  if (close(fd) != 0) ok = false;
  if (!ok) {
    unlink(tmp.c_str());
    return false;
  }
  if (rename(tmp.c_str(), path.c_str()) != 0) {
    unlink(tmp.c_str());
    return false;
  }
  return true;
}

}  // namespace sr
