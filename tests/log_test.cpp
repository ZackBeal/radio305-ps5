// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 ZackBeal
// Tiered logger (L5-1 / L5-14 / L5-16): level gate, per-call-site throttle,
// 1024-byte truncation marker, 0600 log files (also after rotation), and the
// gated-closed perf smoke check. Also: the severity tag, the run tag, the
// wall-clock anchor, the debug.txt TTL escalation, the diagnostic ring, and
// incident dumps (async write, 3-per-run cap, 5-file retention).
#undef NDEBUG
#include <cassert>

#include <dirent.h>
#include <sys/stat.h>
#include <unistd.h>
#include <utime.h>

#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <string>
#include <thread>
#include <vector>

#include "platform/log.hpp"
#include "platform/platform.hpp"

using namespace sr;

namespace {

void removeTree(const std::string& path) {
  struct stat st {};
  if (::lstat(path.c_str(), &st) != 0) return;
  if (S_ISDIR(st.st_mode)) {
    DIR* d = ::opendir(path.c_str());
    if (d) {
      while (const dirent* e = ::readdir(d)) {
        const std::string name = e->d_name;
        if (name == "." || name == "..") continue;
        removeTree(path + "/" + name);
      }
      ::closedir(d);
    }
    ::rmdir(path.c_str());
  } else {
    ::unlink(path.c_str());
  }
}

struct TempDirGuard {
  std::string root;
  ~TempDirGuard() {
    if (!root.empty()) removeTree(root);
  }
};

std::string makeTempDir(const char* prefix) {
  std::vector<std::string> candidates;
  if (const char* env = std::getenv("TMPDIR"); env && *env) candidates.emplace_back(env);
  candidates.emplace_back("/tmp/opencode");
  candidates.emplace_back("/tmp");
  for (std::string base : candidates) {
    while (base.size() > 1 && base.back() == '/') base.pop_back();
    char tmpl[512];
    const int n = std::snprintf(tmpl, sizeof tmpl, "%s/%s_XXXXXX", base.c_str(), prefix);
    if (n < 0 || static_cast<size_t>(n) >= sizeof tmpl) continue;
    if (::mkdtemp(tmpl)) return tmpl;
  }
  return {};
}

off_t fileSize(const std::string& path) {
  struct stat st {};
  if (::stat(path.c_str(), &st) != 0) return -1;
  return st.st_size;
}

mode_t fileMode(const std::string& path) {
  struct stat st {};
  if (::stat(path.c_str(), &st) != 0) return 0777;
  return st.st_mode & 0777;
}

bool fileExists(const std::string& path) { return ::access(path.c_str(), F_OK) == 0; }

std::string readAll(const std::string& path) {
  std::string out;
  FILE* f = std::fopen(path.c_str(), "rb");
  if (!f) return out;
  char buf[4096];
  size_t n = 0;
  while ((n = std::fread(buf, 1, sizeof buf, f)) > 0) out.append(buf, n);
  std::fclose(f);
  return out;
}

void writeFile(const std::string& path, const std::string& body) {
  FILE* f = std::fopen(path.c_str(), "wb");
  assert(f != nullptr);
  (void)std::fwrite(body.data(), 1, body.size(), f);
  std::fclose(f);
}

size_t countOf(const std::string& hay, const std::string& needle) {
  size_t n = 0;
  for (size_t p = hay.find(needle); p != std::string::npos; p = hay.find(needle, p + needle.size())) ++n;
  return n;
}

// Incident files in a directory (names "incident-*.txt"; not the ".tmp" leftovers).
size_t countIncidents(const std::string& dir) {
  size_t n = 0;
  DIR* d = ::opendir(dir.c_str());
  if (!d) return 0;
  while (const dirent* e = ::readdir(d)) {
    const std::string name = e->d_name;
    if (name.rfind("incident-", 0) == 0 && name.size() >= 4 && name.compare(name.size() - 4, 4, ".txt") == 0)
      ++n;
  }
  ::closedir(d);
  return n;
}

// The last message body in the log file: the text after "[ts][X] " (or after
// "[ts][X] run=<tag> " when a run tag is set).
std::string lastLogMsg(const std::string& path) {
  std::string contents = readAll(path);
  while (!contents.empty() && contents.back() == '\n') contents.pop_back();
  const size_t nl = contents.rfind('\n');
  std::string line = nl == std::string::npos ? contents : contents.substr(nl + 1);
  const size_t p = line.find("] ");
  return p == std::string::npos ? line : line.substr(p + 2);
}

// The whole last line, including its "[sec.msec][X]" timestamp prefix.
std::string lastLogLine(const std::string& path) {
  std::string contents = readAll(path);
  while (!contents.empty() && contents.back() == '\n') contents.pop_back();
  const size_t nl = contents.rfind('\n');
  return nl == std::string::npos ? contents : contents.substr(nl + 1);
}

// Milliseconds from a line's "[sec.msec][X] ..." prefix.
uint64_t logLineTimestampMs(const std::string& line) {
  unsigned long long sec = 0;
  unsigned long long msec = 0;
  if (std::sscanf(line.c_str(), "[%llu.%llu]", &sec, &msec) != 2) return ~uint64_t(0);
  return uint64_t(sec) * 1000u + uint64_t(msec);
}

}  // namespace

int main() {
  const std::string dir = makeTempDir("log_test");
  assert(!dir.empty());
  TempDirGuard guard{dir};
  assert(::chdir(dir.c_str()) == 0);

  // Host kDataDir is ./.radio305, resolved lazily on the first log call.
  const std::string logPath = dir + "/.radio305/radio305.log";
  const std::string oldLogPath = logPath + ".1";

  // Default level is Info.
  assert(gLogLevelAtomic.load() == int(LogLevel::Info));
  // The ring captures every level by default, including suppressed Debug.
  assert(gRingLevelAtomic.load() == int(LogLevel::Debug));
  assert(shouldCapture(LogLevel::Debug));
  assert(gDebugUntilMs.load() == 0);

  // shouldEmit per level.
  gLogLevelAtomic.store(int(LogLevel::Warn), std::memory_order_relaxed);
  assert(shouldEmit(LogLevel::Err));
  assert(shouldEmit(LogLevel::Warn));
  assert(!shouldEmit(LogLevel::Info));
  assert(!shouldEmit(LogLevel::Debug));
  gLogLevelAtomic.store(int(LogLevel::Info), std::memory_order_relaxed);
  assert(shouldEmit(LogLevel::Info));
  assert(!shouldEmit(LogLevel::Debug));

  // First log creates the file 0600. Pre-create a stale log with loose
  // permissions so the startup rename's chmod to 0600 is exercised too.
  assert(::mkdir((dir + "/.radio305").c_str(), 0700) == 0);
  {
    FILE* f = std::fopen(logPath.c_str(), "wb");
    assert(f != nullptr);
    std::fputs("stale\n", f);
    std::fclose(f);
    assert(::chmod(logPath.c_str(), 0644) == 0);
  }
  logInfo("hello log_test");
  assert(fileSize(logPath) > 0);
  assert(fileMode(logPath) == 0600);
  assert(fileMode(oldLogPath) == 0600);
  // The first line of a new file is the UTC wall-clock anchor, then the line itself
  // with its severity tag.
  {
    const std::string c = readAll(logPath);
    assert(c.find("# log opened: wall-clock UTC 20") != std::string::npos);
    assert(c.find("][I] hello log_test\n") != std::string::npos);
    assert(c.find("stale") == std::string::npos);  // the old log moved to .1
  }

  // Level filter: a gated-off line makes no file write.
  {
    const off_t before = fileSize(logPath);
    logDbg("this must not reach the file %d", 1);
    assert(fileSize(logPath) == before);
    logInfo("info does reach the file");
    assert(fileSize(logPath) > before);
    gLogLevelAtomic.store(int(LogLevel::Err), std::memory_order_relaxed);
    const off_t errBefore = fileSize(logPath);
    logInfo("suppressed at err level");
    assert(fileSize(logPath) == errBefore);
    logErr("error line at err level");
    assert(fileSize(logPath) > errBefore);
    // Legacy logf always emits, even when its Info level would be filtered out.
    const off_t legacyBefore = fileSize(logPath);
    logf("legacy logf still emits at err level");
    assert(fileSize(logPath) > legacyBefore);
    gLogLevelAtomic.store(int(LogLevel::Info), std::memory_order_relaxed);
  }

  // Truncation: a 2 KB format argument yields a line ending in "...".
  {
    const std::string big(2048, 'a');
    logInfo("%s", big.c_str());
    const std::string contents = readAll(logPath);
    assert(!contents.empty());
    std::string line = contents;
    while (!line.empty() && line.back() == '\n') line.pop_back();
    const size_t nl = line.rfind('\n');
    if (nl != std::string::npos) line = line.substr(nl + 1);
    assert(line.size() >= 3);
    assert(line.substr(line.size() - 3) == "...");
  }

  // Boundary: 1019 and 1020 bytes fit with no marker; 1021 truncates.
  {
    const std::string m1019(1019, 'b');
    logInfo("%s", m1019.c_str());
    assert(lastLogMsg(logPath) == m1019);
    const std::string m1020(1020, 'b');
    logInfo("%s", m1020.c_str());
    assert(lastLogMsg(logPath) == m1020);
    const std::string m1021(1021, 'b');
    logInfo("%s", m1021.c_str());
    assert(lastLogMsg(logPath) == std::string(1020, 'b') + "...");
  }

  // A pending throttle suffix survives the cap: the content is squeezed (with
  // a "..." marker) to make room, and the "[+N suppressed in Ts]" tail shows.
  {
    gThrottleSuppressed = 7;
    gThrottleWindowMs = 2000;  // rounds up to 2s
    const std::string big(2000, 'c');
    logInfo("%s", big.c_str());
    gThrottleSuppressed = 0;
    gThrottleWindowMs = 0;
    const std::string got = lastLogMsg(logPath);
    const std::string tail = " [+7 suppressed in 2s]";
    assert(got.size() == 1023);
    assert(got.size() > tail.size());
    assert(got.substr(got.size() - tail.size()) == tail);
    const std::string content = got.substr(0, got.size() - tail.size());
    assert(content.size() >= 3 && content.substr(content.size() - 3) == "...");
    assert(content.find_first_not_of('c') == content.size() - 3);
  }

  // Per-call-site throttle: opens once, then suppresses and counts; a reopen
  // snapshots and resets the count.
  {
    ThrottleSlot slot;
    gThrottleSuppressed = 0;
    gThrottleWindowMs = 0;
    assert(throttleOpen(slot, 60000));
    assert(slot.suppressed.load() == 0);
    assert(gThrottleSuppressed == 0);
    for (int i = 0; i < 3; ++i) assert(!throttleOpen(slot, 60000));
    assert(slot.suppressed.load() == 3);
    // cooldown 0 opens immediately; the snapshot moves to the emitter hand-off.
    assert(throttleOpen(slot, 0));
    assert(slot.suppressed.load() == 0);
    assert(gThrottleSuppressed == 3);
    // Clear the hand-off so the next direct log line has no suffix.
    gThrottleSuppressed = 0;
    gThrottleWindowMs = 0;
  }

  // Rotation keeps both the new log and .1 at 0600.
  {
    const std::string longLine(1000, 'r');
    for (int i = 0; i < 4300; ++i) logInfo("%s", longLine.c_str());
    assert(fileSize(oldLogPath) > 0);
    assert(fileMode(oldLogPath) == 0600);
    assert(fileMode(logPath) == 0600);
  }

  // Severity tags and the run tag (first 8 letters or digits of the token).
  {
    logWarn("sev-warn-line");
    assert(readAll(logPath).find("][W] sev-warn-line\n") != std::string::npos);
    logErr("sev-err-line");
    assert(readAll(logPath).find("][E] sev-err-line\n") != std::string::npos);

    setLogRunToken("ab12CD34ef");  // only the first 8 characters are kept
    logInfo("token-line");
    assert(readAll(logPath).find("][I] run=ab12CD34 token-line\n") != std::string::npos);
    setLogRunToken("bad/tok");  // stops at the first character that is not safe for a tag
    logInfo("partial-token-line");
    assert(readAll(logPath).find("][I] run=bad partial-token-line\n") != std::string::npos);
    setLogRunToken("");  // cleared: no tag
    logInfo("untagged-line");
    assert(readAll(logPath).find("][I] untagged-line\n") != std::string::npos);
  }

  // Debug TTL escalation from debug.txt: enable, expiry, one-shot unlink, rejects.
  {
    const std::string debugPath = std::string(kDataDir) + "/debug.txt";
    const uint64_t t0 = 1000000;  // synthetic monotonic ms
    pollDebugTtlFile(debugPath, t0);  // no file: nothing happens
    assert(gDebugUntilMs.load() == 0);

    writeFile(debugPath, "ttl=120\n");
    pollDebugTtlFile(debugPath, t0);
    assert(!fileExists(debugPath));  // unlinked before it was applied
    assert(gDebugUntilMs.load() == t0 + 120000);
    assert(readAll(logPath).find("debug: verbose logging for 120 s") != std::string::npos);
    tickDebugTtl(t0 + 1000);
    assert(shouldEmit(LogLevel::Debug));
    logDbg("ttl-window-marker");
    assert(readAll(logPath).find("ttl-window-marker") != std::string::npos);
    tickDebugTtl(t0 + 119999);
    assert(shouldEmit(LogLevel::Debug));
    tickDebugTtl(t0 + 120000);  // expiry
    assert(!shouldEmit(LogLevel::Debug));
    assert(gDebugUntilMs.load() == 0);
    tickDebugTtl(t0 + 130000);  // a later tick does not log the end again
    assert(countOf(readAll(logPath), "verbose logging ended") == 1);

    // Clamping: short values are raised to 60 s, long ones capped at 1800 s.
    writeFile(debugPath, "ttl=5");
    pollDebugTtlFile(debugPath, t0);
    assert(gDebugUntilMs.load() == t0 + 60000);
    gDebugUntilMs.store(0);
    writeFile(debugPath, "  ttl=99999\r\n");
    pollDebugTtlFile(debugPath, t0);
    assert(gDebugUntilMs.load() == t0 + 1800000);
    gDebugUntilMs.store(0);

    // Malformed or oversized: removed, nothing applied.
    const std::string bad[] = {"ttl=abc\n", "ttl=\n", "ttl=60 extra\n", "120\n", "ttl=1234567890\n",
                               "ttl=" + std::string(300, '1')};
    for (const std::string& body : bad) {
      writeFile(debugPath, body);
      pollDebugTtlFile(debugPath, t0);
      assert(!fileExists(debugPath));
      assert(gDebugUntilMs.load() == 0);
    }

    // A symlink is never followed: the link goes, the target stays, nothing is applied.
    const std::string target = dir + "/ttl-target.txt";
    writeFile(target, "ttl=120\n");
    assert(::symlink(target.c_str(), debugPath.c_str()) == 0);
    pollDebugTtlFile(debugPath, t0);
    assert(!fileExists(debugPath));
    assert(fileExists(target));
    assert(gDebugUntilMs.load() == 0);

    // A debug.txt that cannot be removed (here: a directory, unlink fails): throttled
    // warning, and the TTL is NOT armed so a non-removable file cannot extend debug forever.
    assert(::mkdir(debugPath.c_str(), 0700) == 0);
    pollDebugTtlFile(debugPath, t0);
    assert(gDebugUntilMs.load() == 0);
    assert(fileExists(debugPath));
    assert(::rmdir(debugPath.c_str()) == 0);
  }

  // Ring gate: with the ring level raised to Err, a Debug line is no longer captured.
  {
    gRingLevelAtomic.store(int(LogLevel::Err), std::memory_order_relaxed);
    assert(!shouldCapture(LogLevel::Debug));
    assert(shouldCapture(LogLevel::Err));
    gRingLevelAtomic.store(int(LogLevel::Debug), std::memory_order_relaxed);
    assert(shouldCapture(LogLevel::Debug));
  }

  // Incident dumps: a suppressed Debug line reaches the dump (not the file); the
  // write happens at the flush, not at the request; a request while one is pending is
  // dropped; the 4th dump of the run is over the cap; the newest 5 files are kept.
  {
    const std::string dataDir = kDataDir;
    const std::string incDir = dataDir + "/incidents";
    assert(::mkdir(incDir.c_str(), 0700) == 0);
    for (int i = 1; i <= 4; ++i) {  // older files: pruned first (oldest mtime)
      const std::string p = incDir + "/incident-old-" + std::to_string(i) + ".txt";
      writeFile(p, "old\n");
      struct utimbuf ut {};
      ut.actime = ut.modtime = static_cast<time_t>(946684800 + i);  // 2000-01-01 + i s
      assert(::utime(p.c_str(), &ut) == 0);
    }
    assert(countIncidents(incDir) == 4);

    logDbg("ring-marker-%d", 42);  // suppressed at level Info, but captured
    // A stale ".tmp" left by an earlier SIGKILL is not a dump and is pruned on the next flush.
    const std::string staleTmp = incDir + "/incident-none-99.txt.tmp";
    writeFile(staleTmp, "stale tmp\n");
    assert(fileExists(staleTmp));
    assert(readAll(logPath).find("ring-marker-42") == std::string::npos);
    recordRingVitals("vitals-probe");  // ring only: not in the file
    assert(readAll(logPath).find("vitals-probe") == std::string::npos);

    assert(requestIncidentDump("tag-one", "hang-1", "vitals-line-1"));
    assert(countIncidents(incDir) == 4);  // the request itself writes nothing
    assert(flushPendingIncidentDump(dataDir));
    const std::string first = incDir + "/incident-none-1.txt";
    assert(fileExists(first));
    assert(fileMode(first) == 0600);
    const std::string body = readAll(first);
    assert(body.find("radio305 incident dump run=none seq=1") != std::string::npos);
    assert(body.find("tag=tag-one hang=hang-1") != std::string::npos);
    assert(body.find("vitals: vitals-line-1") != std::string::npos);
    assert(body.find("ring-marker-42") != std::string::npos);
    assert(body.find("V vitals-probe") != std::string::npos);
    assert(countIncidents(incDir) == 5);  // 4 old + 1: within the retention limit
    assert(!fileExists(staleTmp));

    // While one dump is pending, a second request is dropped (not queued).
    assert(requestIncidentDump("tag-two", "hang-2", "vitals-line-2"));
    assert(!requestIncidentDump("tag-two-again", "hang-2", "vitals-line-2"));
    assert(flushPendingIncidentDump(dataDir));
    assert(fileExists(incDir + "/incident-none-2.txt"));
    assert(!fileExists(incDir + "/incident-old-1.txt"));  // 6 files: the oldest goes
    assert(countIncidents(incDir) == 5);

    assert(requestIncidentDump("tag-three", "hang-3", "vitals-line-3"));
    assert(flushPendingIncidentDump(dataDir));
    assert(fileExists(incDir + "/incident-none-3.txt"));
    assert(!fileExists(incDir + "/incident-old-2.txt"));
    assert(fileExists(incDir + "/incident-old-3.txt"));
    assert(fileExists(incDir + "/incident-old-4.txt"));
    assert(countIncidents(incDir) == 5);

    // Fourth of the run: over the cap, nothing is written.
    assert(!requestIncidentDump("tag-four", "hang-4", "vitals-line-4"));
    assert(!flushPendingIncidentDump(dataDir));  // nothing pending after a dropped request
    assert(!fileExists(incDir + "/incident-none-4.txt"));
    assert(countIncidents(incDir) == 5);

    const IncidentStats st = incidentStats();
    assert(st.accepted == 3);
    assert(st.dropped == 2);
    assert(st.written == 3);
    assert(st.failed == 0);

    // The test hook clears the per-run cap and counters; the dump sequence
    // keeps advancing so the next file has a fresh name, and retention stays 5.
    resetIncidentDumpStateForTest();
    assert(incidentStats().accepted == 0);
    assert(requestIncidentDump("tag-five", "hang-5", "vitals-line-5"));
    assert(flushPendingIncidentDump(dataDir));
    assert(fileExists(incDir + "/incident-none-4.txt"));
    assert(countIncidents(incDir) == 5);
  }

  // Resource sampler: best effort, never blocks; on Linux both values are known.
  {
    int64_t rssKb = 0;
    int openFds = 0;
    const int rc = sampleProcResources(rssKb, openFds);
#if defined(__linux__)
    assert(rc == 0);
    assert(rssKb > 0);
    assert(openFds >= 3);  // stdin, stdout, stderr at least
#else
    assert(rc == -1 || rc == 0);
    assert(rssKb == -1 || rssKb > 0);
#endif
  }

  // Perf smoke check: gated-closed SR_LOGT takes no mutex / file work.
  // min-over-rounds resists scheduler preemption; the volatile sink prevents
  // the compiler from hoisting the atomic load out of the inner loop.
  {
    gLogLevelAtomic.store(int(LogLevel::Info), std::memory_order_relaxed);
    double minNs = 1e30;
    for (int round = 0; round < 100; ++round) {
      volatile int sink = 0;
      const auto t0 = std::chrono::steady_clock::now();
      for (int i = 0; i < 10000; ++i) {
        SR_LOGT(::sr::LogLevel::Debug, 1000u, "gated %d", i);
        sink += int(::sr::shouldEmit(LogLevel::Debug));
      }
      const auto t1 = std::chrono::steady_clock::now();
      const double ns = std::chrono::duration<double, std::nano>(t1 - t0).count() / 10000.0;
      if (ns < minNs) minNs = ns;
      (void)sink;
    }
    std::printf("log_test: gated SR_LOGT min %.2f ns/call (100x10000)\n", minNs);
    assert(minNs < 200.0);
  }

  // SPSC sink log queue: wraparound across flushes, overflow drops, enqueue-time
  // timestamps, bounded drain batches, truncation, and non-producer fallback.
  {
    resetSinkLogForTest();
    bindSinkLogProducerThread();
    // Wraparound: 150 entries in batches of 3, draining each batch (< capacity).
    for (int i = 0; i < 50; ++i) {
      for (int j = 0; j < 3; ++j) logSinkAsync(LogLevel::Info, "sinkwrap-%02d-%d", i, j);
      assert(flushSinkLogs(16) == 3);
    }
    assert(sinkLogDroppedCount() == 0);
    const std::string wrapContents = readAll(logPath);
    // Count each unique marker (format above is zero-padded index then -j).
    size_t wrapFound = 0;
    for (int i = 0; i < 50; ++i)
      for (int j = 0; j < 3; ++j) {
        char mark[32];
        std::snprintf(mark, sizeof mark, "sinkwrap-%02d-%d", i, j);
        wrapFound += countOf(wrapContents, mark);
      }
    assert(wrapFound == 150);

    // Overflow: 70 enqueued without draining keeps 64 and increments dropped by 6.
    resetSinkLogForTest();
    for (int i = 0; i < 70; ++i) logSinkAsync(LogLevel::Info, "sinkdrop-%02d", i);
    assert(sinkLogDroppedCount() == 6);
    assert(flushSinkLogs(64) == 64);
    assert(sinkLogDroppedCount() == 6);
    assert(flushSinkLogs(16) == 0);
    const std::string dropContents = readAll(logPath);
    assert(countOf(dropContents, "sinkdrop-") == 64);
    assert(countOf(dropContents, "sink log: dropped 6 message(s) (queue full)") == 1);
    // No new drops: another flush writes no second warning.
    assert(flushSinkLogs(16) == 0);
    assert(countOf(readAll(logPath), "sink log: dropped") == 1);

    // Enqueue-time timestamp is preserved (not the flush time).
    resetSinkLogForTest();
    const uint64_t t0 = monotonicNowMs();
    logSinkAsync(LogLevel::Info, "sink-ts-marker");
    const uint64_t t1 = monotonicNowMs();
    std::this_thread::sleep_for(std::chrono::milliseconds(30));
    assert(flushSinkLogs(16) == 1);
    assert(lastLogMsg(logPath) == "sink-ts-marker");
    const uint64_t lineTs = logLineTimestampMs(lastLogLine(logPath));
    assert(lineTs != ~uint64_t(0) && lineTs >= t0 && lineTs <= t1);

    // Quit path: entries queued without an intermediate flushSinkLogs(16) are
    // drained by the final flushSinkLogs(64) with their original enqueue times.
    resetSinkLogForTest();
    const uint64_t quitT0 = monotonicNowMs();
    logSinkAsync(LogLevel::Info, "sinkquit-enter");
    logSinkAsync(LogLevel::Info, "sinkquit-mid-1");
    logSinkAsync(LogLevel::Info, "sinkquit-mid-2");
    logSinkAsync(LogLevel::Info, "sinkquit-exit");
    const uint64_t quitT1 = monotonicNowMs();
    std::this_thread::sleep_for(std::chrono::milliseconds(25));
    assert(flushSinkLogs(64) == 4);
    assert(flushSinkLogs(16) == 0);
    assert(sinkLogDroppedCount() == 0);
    const std::string quitContents = readAll(logPath);
    assert(quitContents.find("sinkquit-enter") != std::string::npos);
    assert(quitContents.find("sinkquit-mid-1") != std::string::npos);
    assert(quitContents.find("sinkquit-mid-2") != std::string::npos);
    assert(quitContents.find("sinkquit-exit") != std::string::npos);
    assert(lastLogMsg(logPath) == "sinkquit-exit");
    // Every drained line kept its enqueue-time timestamp (not the later flush time).
    {
      int seen = 0;
      for (size_t p = quitContents.find("sinkquit-"); p != std::string::npos;
           p = quitContents.find("sinkquit-", p + 1)) {
        const size_t lineStart = p == 0 ? 0 : quitContents.rfind('\n', p - 1);
        const size_t start = lineStart == std::string::npos ? 0 : lineStart + 1;
        const std::string line = quitContents.substr(start, p - start + 8);
        const uint64_t ts = logLineTimestampMs(line);
        assert(ts != ~uint64_t(0));
        assert(ts >= quitT0 && ts <= quitT1);
        ++seen;
      }
      assert(seen == 4);
    }

    // Bounded maxBatch drain.
    resetSinkLogForTest();
    for (int i = 0; i < 10; ++i) logSinkAsync(LogLevel::Info, "sinkbatch-%02d", i);
    assert(flushSinkLogs(4) == 4);
    assert(flushSinkLogs(4) == 4);
    assert(flushSinkLogs(16) == 2);
    assert(flushSinkLogs(16) == 0);
    assert(countOf(readAll(logPath), "sinkbatch-") == 10);

    // Explicit truncation: > 319 chars becomes 316 chars + "...".
    resetSinkLogForTest();
    const std::string tooLong(400, 'x');
    logSinkAsync(LogLevel::Info, "%s", tooLong.c_str());
    assert(flushSinkLogs(16) == 1);
    assert(lastLogMsg(logPath) == std::string(316, 'x') + "...");

    // Exactly 319 chars fits without a marker.
    resetSinkLogForTest();
    const std::string fits(319, 'y');
    logSinkAsync(LogLevel::Info, "%s", fits.c_str());
    assert(flushSinkLogs(16) == 1);
    assert(lastLogMsg(logPath) == fits);

    // A non-producer thread logs synchronously and never touches the SPSC queue.
    resetSinkLogForTest();
    std::thread other([&] { logSinkAsync(LogLevel::Info, "sink-sync-fallback"); });
    other.join();
    assert(readAll(logPath).find("sink-sync-fallback") != std::string::npos);
    assert(flushSinkLogs(16) == 0);
    assert(sinkLogDroppedCount() == 0);

    unbindSinkLogProducerThread();
    resetSinkLogForTest();
  }

  std::printf("log_test: ok\n");
  return 0;
}
