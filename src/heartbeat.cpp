// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 ZackBeal
#include "heartbeat.hpp"

#include <fcntl.h>
#include <unistd.h>

#include <atomic>
#include <cerrno>
#include <condition_variable>
#include <cstring>
#include <limits>
#include <mutex>
#include <utility>

#include "platform/platform.hpp"

namespace sr {

HeartbeatWriteResult writeHeartbeatIfAdvanced(
    const std::string& path, uint64_t current, uint64_t& lastWritten,
    std::chrono::steady_clock::time_point& lastErrorLog, std::chrono::steady_clock::time_point now,
    const std::function<void(const std::string&)>& logError) {
  if (current == lastWritten) return HeartbeatWriteResult::kSkipped;

  // Unique, exclusively created temp in the same directory: a stale symlink
  // or hardlink at the predictable path + ".tmp" can neither be followed nor
  // truncated, and concurrent writers cannot clobber each other's temp.
  static std::atomic<uint64_t> seq{0};
  const std::string tmp = path + ".tmp." + std::to_string(::getpid()) + "." +
                          std::to_string(seq.fetch_add(1, std::memory_order_relaxed));
  int fd = ::open(tmp.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW, 0644);
  bool created = false;
  int savedErrno = 0;
  if (fd < 0) {
    savedErrno = errno;
  } else {
    created = true;
    static constexpr char kBeat[] = "ok\n";
    size_t off = 0;
    while (off < sizeof(kBeat) - 1) {
      const ssize_t w = ::write(fd, kBeat + off, sizeof(kBeat) - 1 - off);
      if (w <= 0) {
        savedErrno = errno ? errno : EIO;
        break;
      }
      off += size_t(w);
    }
    if (::close(fd) != 0 && !savedErrno) savedErrno = errno;
    fd = -1;
    if (!savedErrno && ::rename(tmp.c_str(), path.c_str()) != 0) savedErrno = errno;
  }
  if (fd >= 0) ::close(fd);
  if (savedErrno) {
    if (created) ::unlink(tmp.c_str());
    const bool neverLogged = lastErrorLog == std::chrono::steady_clock::time_point{};
    if (neverLogged || now - lastErrorLog >= std::chrono::seconds(60)) {
      lastErrorLog = now;
      const std::string msg = "heartbeat: cannot write " + path + ": " + std::strerror(savedErrno);
      if (logError) logError(msg);
      else logf("%s", msg.c_str());
    }
    return HeartbeatWriteResult::kError;
  }
  lastWritten = current;
  return HeartbeatWriteResult::kWritten;
}

HeartbeatWriter::~HeartbeatWriter() { stop(); }

bool HeartbeatWriter::start(std::string path, std::chrono::milliseconds interval,
                            const std::atomic<bool>* running,
                            std::function<void(const std::string&)> logError) {
  if (thread_.joinable()) stop();
  path_ = std::move(path);
  interval_ = interval;
  running_ = running;
  logError_ = std::move(logError);
  stop_.store(false, std::memory_order_relaxed);
  try {
    thread_ = std::thread([this] { run(); });
  } catch (...) {
    return false;
  }
  return true;
}

void HeartbeatWriter::stop() {
  stop_.store(true, std::memory_order_relaxed);
  {
    std::lock_guard<std::mutex> lock(stopMu_);
  }
  stopCv_.notify_all();
  if (thread_.joinable()) {
    if (thread_.get_id() == std::this_thread::get_id()) thread_.detach();
    else thread_.join();
  }
  if (!path_.empty()) ::unlink(path_.c_str());
}

void HeartbeatWriter::run() {
  // The sentinel forces one beat at startup even before the first bump: if the
  // payload wedges during startup the file exists and then goes stale, instead
  // of never appearing (which sr-launch reads as "heartbeat disabled").
  uint64_t lastWritten = std::numeric_limits<uint64_t>::max();
  std::chrono::steady_clock::time_point lastErrorLog{};
  const auto stopping = [this] {
    return stop_.load(std::memory_order_relaxed) || (running_ && !running_->load(std::memory_order_relaxed));
  };
  while (!stopping()) {
    writeHeartbeatIfAdvanced(path_, heartbeatValue(), lastWritten, lastErrorLog,
                             std::chrono::steady_clock::now(), logError_);
    std::unique_lock<std::mutex> lock(stopMu_);
    stopCv_.wait_for(lock, interval_, stopping);
  }
  ::unlink(path_.c_str());
}

namespace {

HeartbeatWriter& globalWriter() {
  static HeartbeatWriter writer;
  return writer;
}

}  // namespace

bool startHeartbeatWriter(const std::string& path) { return startHeartbeatWriter(path, nullptr); }

bool startHeartbeatWriter(const std::string& path, const std::atomic<bool>* running) {
  (void)heartbeatCounter();  // construct the counter before the writer, so it outlives it at exit
  return globalWriter().start(path, std::chrono::seconds(1), running);
}

void stopHeartbeatWriter() { globalWriter().stop(); }

}  // namespace sr
