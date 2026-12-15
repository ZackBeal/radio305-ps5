// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 ZackBeal
#include "shutdown_deadline.hpp"

#include <fcntl.h>
#include <unistd.h>

#include <atomic>
#include <cerrno>
#include <cstring>
#include <utility>

#if defined(__linux__)
#include <sys/random.h>
#else
#include <cstdlib>  // arc4random_buf: BSDs and the PS5 (same source as net/tls.cpp)
#endif

namespace sr {
namespace {

// Strong OS randomness for the per-run token. Linux: getrandom(2), retrying
// EINTR. Elsewhere (BSD/PS5): arc4random_buf, which cannot fail. There is no
// weaker fallback: failure means no token, never a predictable one.
bool fillRandom(unsigned char* out, size_t len) {
#if defined(__linux__)
  size_t got = 0;
  while (got < len) {
    const ssize_t r = ::getrandom(out + got, len - got, 0);
    if (r < 0) {
      if (errno == EINTR) continue;
      return false;
    }
    if (r == 0) return false;
    got += size_t(r);
  }
  return true;
#else
  arc4random_buf(out, len);  // unqualified, as in net/tls.cpp: <cstdlib> carries it globally there
  return true;
#endif
}

// Publish `contents` at `path` via a unique temp in the same directory +
// rename (the heartbeat writer's pattern): readers atomically see the
// complete old or new file. The temp name carries pid + a per-process
// sequence and is created O_EXCL, so a stale symlink/hardlink at the
// predictable path + ".tmp" is neither followed nor truncated, and
// concurrent writers cannot clobber each other's temp.
bool writeFileAtomic(const std::string& path, const std::string& contents) {
  static std::atomic<uint64_t> seq{0};
  const std::string tmp = path + ".tmp." + std::to_string(::getpid()) + "." +
                          std::to_string(seq.fetch_add(1, std::memory_order_relaxed));
  const int fd = ::open(tmp.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW, 0644);
  if (fd < 0) return false;
  bool ok = true;
  size_t off = 0;
  while (off < contents.size()) {
    const ssize_t w = ::write(fd, contents.data() + off, contents.size() - off);
    if (w <= 0) {
      if (w < 0 && errno == EINTR) continue;
      ok = false;
      break;
    }
    off += size_t(w);
  }
  if (::close(fd) != 0) ok = false;
  if (!ok || ::rename(tmp.c_str(), path.c_str()) != 0) {
    ::unlink(tmp.c_str());
    return false;
  }
  return true;
}

// 1 = read into `out`, 0 = absent (ENOENT), -1 = other error or oversized
// (a valid identity file is ~45 bytes; oversized is malformed, never parsed).
int readSmallFile(const std::string& path, std::string& out) {
  const int fd = ::open(path.c_str(), O_RDONLY);
  if (fd < 0) return errno == ENOENT ? 0 : -1;
  char buf[128];
  size_t total = 0;
  for (;;) {
    if (total >= sizeof buf) {
      ::close(fd);
      return -1;
    }
    const ssize_t r = ::read(fd, buf + total, sizeof buf - total);
    if (r < 0) {
      if (errno == EINTR) continue;
      ::close(fd);
      return -1;
    }
    if (r == 0) break;
    total += size_t(r);
  }
  ::close(fd);
  out.assign(buf, total);
  return 1;
}

}  // namespace

bool makeRunIdentity(RunIdentity& out) {
  static constexpr char kHex[] = "0123456789abcdef";
  unsigned char bytes[16];
  out = RunIdentity{};
  const int pid = int(::getpid());
  if (pid <= 0) return false;
  bool nonzero;
  do {
    if (!fillRandom(bytes, sizeof bytes)) {
      out = RunIdentity{};
      return false;
    }
    nonzero = false;
    for (const unsigned char b : bytes) nonzero = nonzero || b != 0;
  } while (!nonzero);  // an all-zero token is unparseable by design; re-roll
  out.pid = pid;
  for (size_t i = 0; i < sizeof bytes; ++i) {
    out.token[2 * i] = kHex[bytes[i] >> 4];
    out.token[2 * i + 1] = kHex[bytes[i] & 0xF];
  }
  out.token[SR_STOP_INTENT_TOKEN_HEX_LEN] = '\0';
  return sr_stop_intent_token_valid(out.token) != 0;
}

bool beginRun(const std::string& pidPath, const std::string& intentPath, RunIdentity& out) {
  RunIdentity id{};
  if (!makeRunIdentity(id)) {
    out = RunIdentity{};
    return false;
  }
  // Stale intent first: it must never be able to match the PID file below.
  ::unlink(intentPath.c_str());
  ::unlink((intentPath + ".tmp").c_str());
  char buf[SR_STOP_INTENT_TEXT_MAX];
  const int n = sr_stop_intent_format(buf, sizeof buf, id.pid, id.token);
  if (n < 0 || !writeFileAtomic(pidPath, std::string(buf, size_t(n)))) {
    out = RunIdentity{};
    return false;
  }
  out = id;
  return true;
}

bool publishStopIntent(const std::string& intentPath, const RunIdentity& run) {
  char buf[SR_STOP_INTENT_TEXT_MAX];
  const int n = sr_stop_intent_format(buf, sizeof buf, run.pid, run.token);
  if (n < 0) return false;
  return writeFileAtomic(intentPath, std::string(buf, size_t(n)));
}

bool clearRunFiles(const std::string& pidPath, const std::string& intentPath,
                   const RunIdentity& run) {
  bool ok = true;
  const std::string* paths[2] = {&pidPath, &intentPath};
  for (const std::string* path : paths) {
    std::string text;
    const int r = readSmallFile(*path, text);
    if (r == 0) continue;  // already gone: fine
    sr_stop_intent_t parsed{};
    if (r < 0 || !sr_stop_intent_parse(text.data(), text.size(), &parsed) ||
        !sr_stop_intent_matches(&parsed, &run)) {
      ok = false;  // not ours (or unreadable): leave it untouched
      continue;
    }
    if (::unlink(path->c_str()) != 0 && errno != ENOENT) ok = false;
  }
  return ok;
}

ShutdownDeadline::ShutdownDeadline(std::chrono::milliseconds budget)
    : budget_(budget > std::chrono::milliseconds(0) ? budget : kDefaultShutdownBudget) {}

ShutdownDeadline::~ShutdownDeadline() { stop(); }

bool ShutdownDeadline::start() {
  std::lock_guard<std::mutex> lifecycleLock(lifecycleMu_);
  return startLocked();
}

bool ShutdownDeadline::startLocked() {
  // lifecycleMu_ held: any previous worker has already been joined by
  // stopLocked() (or never existed), so clearing stopRequested_ here cannot
  // hide a pending stop from a live worker.
  std::lock_guard<std::mutex> lock(mu_);
  if (started_) return true;
  stopRequested_ = false;
  armed_ = false;
  try {
    thread_ = std::thread([this] { run(); });
  } catch (...) {
    stopRequested_ = true;  // no worker running: stay in the stopped state
    return false;
  }
  started_ = true;
  return true;
}

bool ShutdownDeadline::arm() {
  // Hold lifecycleMu_ across the auto-start and the arming so a concurrent
  // stop()/start() cannot interleave between the two.
  std::lock_guard<std::mutex> lifecycleLock(lifecycleMu_);
  if (!startLocked()) return false;  // auto-start (prestarted normally by main)
  {
    std::lock_guard<std::mutex> lock(mu_);
    if (armed_) return true;  // idempotent: never extend the deadline
    armed_ = true;
    deadline_ = std::chrono::steady_clock::now() + budget_;
  }
  cv_.notify_all();
  return true;
}

void ShutdownDeadline::disarm() {
  // mu_ only, deliberately not lifecycleMu_: disarm cancels just the pending
  // budget. It never clears stopRequested_, starts, or joins, so it stays
  // non-blocking while a stop() is joining (the worker wakes, sees
  // stopRequested_, and exits) and a pending stop always wins.
  {
    std::lock_guard<std::mutex> lock(mu_);
    armed_ = false;
  }
  cv_.notify_all();
}

bool ShutdownDeadline::armed() const {
  std::lock_guard<std::mutex> lock(mu_);
  return armed_;
}

void ShutdownDeadline::stop() {
  // Hold lifecycleMu_ across signalling AND the join below: a concurrent
  // start() blocks here, so it cannot clear stopRequested_ before the old
  // worker observes it (which left that worker waiting forever and this
  // join hung). mu_ is released before joining and the worker never takes
  // lifecycleMu_, so it can still lock mu_, observe stopRequested_, and exit.
  std::lock_guard<std::mutex> lifecycleLock(lifecycleMu_);
  stopLocked();
}

void ShutdownDeadline::stopLocked() {
  std::thread thread;
  {
    std::lock_guard<std::mutex> lock(mu_);
    stopRequested_ = true;
    armed_ = false;
    started_ = false;
    thread = std::move(thread_);
  }
  cv_.notify_all();
  if (!thread.joinable()) return;
  if (thread.get_id() == std::this_thread::get_id()) thread.detach();  // never from the deadline thread
  else thread.join();
}

void ShutdownDeadline::run() {
  std::unique_lock<std::mutex> lock(mu_);
  for (;;) {
    if (stopRequested_) return;
    if (!armed_) {
      cv_.wait(lock, [this] { return stopRequested_ || armed_; });
      continue;
    }
    if (std::chrono::steady_clock::now() >= deadline_) {
      // Emergency path only: no I/O, logging, cleanup, destructors or joins.
      ::_exit(kShutdownDeadlineExitCode);
    }
    cv_.wait_until(lock, deadline_, [this] { return stopRequested_ || !armed_; });
  }
}

}  // namespace sr
