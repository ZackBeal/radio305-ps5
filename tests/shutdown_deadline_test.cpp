// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 ZackBeal
// Shutdown deadline + stop-intent: strict shared parsing, atomic publication,
// clean disarm, and (in forked children, with an independent parent timeout)
// a blocked cleanup being ended by _exit(124) on the original budget.
#include <signal.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>
#include <dirent.h>

#include <cerrno>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <string>
#include <thread>
#include <vector>

#include "shutdown_deadline.hpp"

using namespace sr;
using namespace std::chrono_literals;
static int g_fail = 0;
#define CHECK(c) \
  do { if (!(c)) { std::fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); ++g_fail; } } while (0)

namespace {

// 32 lowercase hex chars, not all zero.
const char* kTok = "0123456789abcdeffedcba9876543210";
const char* kTok2 = "aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa";

std::string line(const std::string& pid, const std::string& tok) { return pid + " " + tok + "\n"; }

bool parseOk(const std::string& s, sr_stop_intent_t* out) {
  sr_stop_intent_t local{};
  return sr_stop_intent_parse(s.data(), s.size(), out ? out : &local) != 0;
}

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

// Try $TMPDIR, then /tmp/opencode (local dev), then /tmp (CI runners
// usually have no /tmp/opencode). Returns empty when all fail.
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

std::string readAll(const std::string& path) {
  std::string out;
  FILE* f = std::fopen(path.c_str(), "rb");
  if (!f) return out;
  char buf[128];
  const size_t n = std::fread(buf, 1, sizeof buf, f);
  out.assign(buf, n);
  std::fclose(f);
  return out;
}

bool writeAll(const std::string& path, const std::string& s) {
  FILE* f = std::fopen(path.c_str(), "wb");
  if (!f) return false;
  const bool ok = std::fwrite(s.data(), 1, s.size(), f) == s.size();
  return ok && std::fclose(f) == 0;
}

// Independent parent-side bound: poll WNOHANG, SIGKILL past the timeout.
// Returns true when the child exited on its own; elapsed is milliseconds.
bool waitExit(pid_t pid, std::chrono::milliseconds timeout, int& status, long long& elapsedMs) {
  const auto t0 = std::chrono::steady_clock::now();
  status = 0;
  for (;;) {
    const pid_t r = ::waitpid(pid, &status, WNOHANG);
    if (r == pid) {
      elapsedMs = std::chrono::duration_cast<std::chrono::milliseconds>(
                      std::chrono::steady_clock::now() - t0).count();
      return true;
    }
    if (r < 0 && errno != EINTR) return false;
    if (std::chrono::steady_clock::now() - t0 >= timeout) {
      ::kill(pid, SIGKILL);
      ::waitpid(pid, &status, 0);
      elapsedMs = std::chrono::duration_cast<std::chrono::milliseconds>(
                      std::chrono::steady_clock::now() - t0).count();
      return false;
    }
    std::this_thread::sleep_for(5ms);
  }
}

enum ChildMode { kCleanCancel, kBlocked, kRearm, kCleanStop, kConcurrentStopStart };

[[noreturn]] void runChild(ChildMode mode) {
  switch (mode) {
    case kCleanCancel: {
      ShutdownDeadline d(200ms);
      CHECK(d.start());
      CHECK(d.arm());
      d.disarm();  // cancelled well inside the budget
      std::this_thread::sleep_for(600ms);  // past the budget: must survive
      ::_exit(0);
    }
    case kBlocked: {
      ShutdownDeadline d(250ms);
      CHECK(d.start());
      CHECK(d.arm());
      for (;;) std::this_thread::sleep_for(50ms);  // cleanup wedged forever
    }
    case kRearm: {
      ShutdownDeadline d(600ms);
      CHECK(d.start());
      CHECK(d.arm());
      std::this_thread::sleep_for(300ms);
      CHECK(d.arm());  // must NOT extend past the first 600 ms
      for (;;) std::this_thread::sleep_for(50ms);
    }
    case kCleanStop: {
      ShutdownDeadline d(200ms);
      CHECK(d.start());
      CHECK(d.arm());
      std::this_thread::sleep_for(50ms);
      d.disarm();
      d.stop();  // clean cancel + join
      std::this_thread::sleep_for(400ms);
      ::_exit(7);
    }
    case kConcurrentStopStart: {
      // Regression: a start() racing a stop()'s join must not clear
      // stopRequested_ before the old worker observes it (that worker then
      // waited forever and the joining stop() hung). Fixed iteration counts
      // only; the parent's waitExit timeout bounds a hang on buggy code.
      // Never armed, so the 5 s budget cannot fire during the hammering.
      ShutdownDeadline d(5000ms);
      CHECK(d.start());
      std::thread stopper([&d] {
        for (int i = 0; i < 200; ++i) d.stop();
      });
      std::thread starter1([&d] {
        for (int i = 0; i < 20000; ++i) (void)d.start();
      });
      std::thread starter2([&d] {
        for (int i = 0; i < 20000; ++i) (void)d.start();
      });
      std::thread disarmer([&d] {  // disarm during joins: must not hang/resurrect
        for (int i = 0; i < 5000; ++i) d.disarm();
      });
      stopper.join();
      starter1.join();
      starter2.join();
      disarmer.join();
      d.stop();
      ::_exit(42);
    }
  }
  ::_exit(90);
}

void forkCase(ChildMode mode, int expectCode, long long minMs, long long maxMs) {
  std::fflush(stdout);
  std::fflush(stderr);
  const pid_t pid = ::fork();
  CHECK(pid >= 0);
  if (pid < 0) return;
  if (pid == 0) runChild(mode);
  int status = 0;
  long long elapsed = 0;
  const bool exited = waitExit(pid, 4000ms, status, elapsed);
  CHECK(exited);  // the parent's own timeout is the backstop, never the test's hang
  CHECK(WIFEXITED(status));
  if (WIFEXITED(status)) CHECK(WEXITSTATUS(status) == expectCode);
  CHECK(elapsed >= minMs && elapsed <= maxMs);
}

}  // namespace

int main() {
  CHECK(std::strlen(kTok) == SR_STOP_INTENT_TOKEN_HEX_LEN);
  CHECK(kDefaultShutdownBudget == 5000ms);
  CHECK(kShutdownDeadlineExitCode == 124);

  // ---- strict parser: valid forms ----
  {
    sr_stop_intent_t id{};
    CHECK(parseOk(line("123", kTok), &id) && id.pid == 123 && std::strcmp(id.token, kTok) == 0);
    CHECK(parseOk("123 " + std::string(kTok), &id) && id.pid == 123);  // no trailing LF
    CHECK(parseOk(line("7", kTok), &id) && id.pid == 7);
    CHECK(parseOk(line("2147483647", kTok), &id) && id.pid == 2147483647);
  }

  // ---- strict parser: malformed/stale forms ----
  {
    const std::string tok(kTok);
    const std::string bad[] = {
        "",                                            // empty
        "123\n",                                       // legacy PID-only file
        "123 \n",                                      // missing token
        tok + "\n",                                    // missing pid
        line("0123", tok),                             // leading zero
        line("0", tok),                                // pid zero
        line("-1", tok),                               // sign
        line("+1", tok),                               // sign
        line("12a", tok),                              // junk in pid
        line("2147483648", tok),                       // pid overflow
        "123  " + tok + "\n",                          // double space
        "123\t" + tok + "\n",                          // tab separator
        " 123 " + tok + "\n",                          // leading space
        line("123", "0123456789ABCDEFFEDCBA9876543210"),  // uppercase hex
        line("123", tok.substr(0, 31)),                // short token
        line("123", tok + "a"),                        // long token
        line("123", "00000000000000000000000000000000"),  // all-zero token
        line("123", "0123456789abcdeffedcba987654321g"),  // non-hex char
        "123 " + tok + " extra\n",                     // extra field
        "123 " + tok + " \n",                          // trailing space
        "123 " + tok + "\n\n",                         // second line
        "123 " + tok + "\r\n",                         // CR
        "123 " + tok + "x\n",                          // trailing junk
    };
    for (const std::string& s : bad) CHECK(!parseOk(s, nullptr));
  }

  // ---- format + match + deliberate decision (shared with the C launcher) ----
  {
    char buf[SR_STOP_INTENT_TEXT_MAX];
    const int n = sr_stop_intent_format(buf, sizeof buf, 123, kTok);
    CHECK(n > 0 && std::string(buf, size_t(n)) == line("123", kTok));
    CHECK(sr_stop_intent_format(buf, sizeof buf, 0, kTok) < 0);
    CHECK(sr_stop_intent_format(buf, sizeof buf, 123, "xyz") < 0);
    CHECK(sr_stop_intent_format(buf, 8, 123, kTok) < 0);  // too small

    sr_stop_intent_t a{}, b{};
    CHECK(parseOk(line("123", kTok), &a));
    CHECK(parseOk(line("123", kTok), &b) && sr_stop_intent_matches(&a, &b));
    CHECK(parseOk(line("124", kTok), &b) && !sr_stop_intent_matches(&a, &b));  // wrong pid
    CHECK(parseOk(line("123", kTok2), &b) && !sr_stop_intent_matches(&a, &b));  // stale token

    const std::string pidf = line("123", kTok);
    CHECK(sr_stop_intent_is_deliberate(pidf.data(), pidf.size(), pidf.data(), pidf.size()));
    const std::string stale = line("123", kTok2);
    CHECK(!sr_stop_intent_is_deliberate(pidf.data(), pidf.size(), stale.data(), stale.size()));
    const std::string otherPid = line("124", kTok);
    CHECK(!sr_stop_intent_is_deliberate(pidf.data(), pidf.size(), otherPid.data(), otherPid.size()));
    const std::string legacy = "123\n";  // old PID-only file: no token to match
    CHECK(!sr_stop_intent_is_deliberate(legacy.data(), legacy.size(), pidf.data(), pidf.size()));
    CHECK(!sr_stop_intent_is_deliberate(pidf.data(), pidf.size(), legacy.data(), legacy.size()));
    CHECK(!sr_stop_intent_is_deliberate(pidf.data(), pidf.size(), nullptr, 0));
  }

  // ---- identity, publication, clearing (temp dir) ----
  {
    const std::string dir = makeTempDir("shutdown_deadline_test");
    CHECK(!dir.empty());
    if (!dir.empty()) {
      TempDirGuard guard{dir};
      const std::string pidPath = dir + "/pid";
      const std::string intentPath = dir + "/stop-intent";

      RunIdentity id{};
      CHECK(makeRunIdentity(id));
      CHECK(id.pid == int(::getpid()));
      CHECK(sr_stop_intent_token_valid(id.token));
      RunIdentity id2{};
      CHECK(makeRunIdentity(id2));
      CHECK(std::strcmp(id.token, id2.token) != 0);  // per-run randomness

      // Malformed identities never publish.
      RunIdentity bogus{};
      CHECK(!publishStopIntent(intentPath, bogus));
      CHECK(::access(intentPath.c_str(), F_OK) != 0);

      // Fresh startup: stale intent (and temp) removed before the PID file.
      CHECK(writeAll(intentPath, line("999", kTok)));
      CHECK(writeAll(intentPath + ".tmp", "junk"));
      RunIdentity run{};
      CHECK(beginRun(pidPath, intentPath, run));
      CHECK(::access(intentPath.c_str(), F_OK) != 0);
      CHECK(::access((intentPath + ".tmp").c_str(), F_OK) != 0);
      sr_stop_intent_t fromPid{};
      CHECK(parseOk(readAll(pidPath), &fromPid));
      CHECK(sr_stop_intent_matches(&fromPid, &run));
      // Decimal PID first: a legacy fscanf("%d") reader still works.
      int legacyPid = -1;
      CHECK(std::sscanf(readAll(pidPath).c_str(), "%d", &legacyPid) == 1 && legacyPid == run.pid);

      // Atomic intent publication: exact contents, no temp left behind.
      CHECK(publishStopIntent(intentPath, run));
      sr_stop_intent_t fromIntent{};
      CHECK(parseOk(readAll(intentPath), &fromIntent) && sr_stop_intent_matches(&fromIntent, &run));
      CHECK(::access((intentPath + ".tmp").c_str(), F_OK) != 0);
      CHECK(sr_stop_intent_is_deliberate(readAll(pidPath).data(), readAll(pidPath).size(),
                                          readAll(intentPath).data(), readAll(intentPath).size()));

      // Clearing with another run's identity leaves both files untouched.
      CHECK(!clearRunFiles(pidPath, intentPath, id2));
      CHECK(::access(pidPath.c_str(), F_OK) == 0 && ::access(intentPath.c_str(), F_OK) == 0);

      // Clearing with ours removes the matching PID file; a mismatched
      // intent stays (and the failure is reported).
      const std::string savedIntent = readAll(intentPath);
      CHECK(writeAll(intentPath, line(std::to_string(run.pid), kTok2)));
      CHECK(!clearRunFiles(pidPath, intentPath, run));
      CHECK(::access(pidPath.c_str(), F_OK) != 0);
      CHECK(::access(intentPath.c_str(), F_OK) == 0);

      // Restore ours and clear both.
      CHECK(writeAll(intentPath, savedIntent));
      CHECK(writeAll(pidPath, line(std::to_string(run.pid), run.token)));
      CHECK(clearRunFiles(pidPath, intentPath, run));
      CHECK(::access(pidPath.c_str(), F_OK) != 0 && ::access(intentPath.c_str(), F_OK) != 0);
      CHECK(clearRunFiles(pidPath, intentPath, run));  // already gone: still fine

      // Missing directory: publication fails cleanly.
      RunIdentity run3{};
      CHECK(!beginRun(dir + "/missing/pid", dir + "/missing/stop-intent", run3));
      CHECK(run3.pid == 0);
    }
  }

  // ---- pre-existing symlink at path + ".tmp" must not break publication ----
  // The unique O_EXCL temp ignores the predictable name: beginRun/publishStopIntent
  // still publish, the link target is left untouched.
  {
    const std::string dir = makeTempDir("shutdown_deadline_symlink");
    CHECK(!dir.empty());
    if (!dir.empty()) {
      TempDirGuard guard{dir};
      const std::string pidPath = dir + "/pid";
      const std::string intentPath = dir + "/stop-intent";
      const std::string victim = dir + "/victim";
      CHECK(writeAll(victim, "victim\n"));
      CHECK(::symlink(victim.c_str(), (pidPath + ".tmp").c_str()) == 0);
      CHECK(::symlink(victim.c_str(), (intentPath + ".tmp").c_str()) == 0);
      RunIdentity run{};
      CHECK(beginRun(pidPath, intentPath, run));
      sr_stop_intent_t fromPid{};
      CHECK(parseOk(readAll(pidPath), &fromPid) && sr_stop_intent_matches(&fromPid, &run));
      CHECK(readAll(victim) == "victim\n");
      struct stat st {};
      CHECK(::lstat((pidPath + ".tmp").c_str(), &st) == 0 && S_ISLNK(st.st_mode));
      // Fresh link at the intent's predictable temp, then publish the intent
      // (beginRun unlinked the first one as stale-temp cleanup).
      CHECK(::symlink(victim.c_str(), (intentPath + ".tmp").c_str()) == 0);
      CHECK(publishStopIntent(intentPath, run));
      sr_stop_intent_t fromIntent{};
      CHECK(parseOk(readAll(intentPath), &fromIntent) && sr_stop_intent_matches(&fromIntent, &run));
      CHECK(readAll(victim) == "victim\n");
      CHECK(::lstat((intentPath + ".tmp").c_str(), &st) == 0 && S_ISLNK(st.st_mode));
    }
  }

  // ---- deadline in-process: arm/disarm/stop state machine ----
  {
    ShutdownDeadline d(150ms);
    CHECK(!d.armed());
    CHECK(d.start());
    CHECK(d.start());  // idempotent start
    CHECK(d.arm());
    CHECK(d.armed());
    CHECK(d.arm());  // idempotent arm
    d.disarm();
    CHECK(!d.armed());
    std::this_thread::sleep_for(300ms);  // past the budget: still alive
    d.stop();
    d.stop();  // idempotent stop
    CHECK(!d.armed());
    CHECK(d.arm());  // arm auto-restarts after stop...
    d.disarm();
    d.stop();  // ...and cancels cleanly
  }
  {  // destructor joins a prestarted armed-then-disarmed thread without hanging
    ShutdownDeadline d(100ms);
    CHECK(d.arm());
    d.disarm();
  }

  // ---- deadline in forked children (parent timeout is independent) ----
  forkCase(kCleanCancel, 0, 500, 4000);
  forkCase(kBlocked, kShutdownDeadlineExitCode, 200, 2500);
  forkCase(kRearm, kShutdownDeadlineExitCode, 500, 850);  // extended would be ~900 ms
  forkCase(kCleanStop, 7, 350, 4000);
  forkCase(kConcurrentStopStart, 42, 0, 4000);  // bounded; parent timeout backstops a hang

  std::fprintf(stderr, "shutdown_deadline (%d failure(s))\n", g_fail);
  std::printf("shutdown_deadline (%d failure(s))\n", g_fail);
  return g_fail ? 1 : 0;
}
