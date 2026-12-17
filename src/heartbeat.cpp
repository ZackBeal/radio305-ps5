// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 ZackBeal
#include "heartbeat.hpp"

#include <unistd.h>

#include <atomic>
#include <condition_variable>
#include <limits>
#include <mutex>
#include <utility>

#include "platform/atomic_file.hpp"
#include "platform/platform.hpp"

namespace sr {

HeartbeatWriteResult writeHeartbeatIfAdvanced(
    const std::string& path, uint64_t current, HeartbeatState& state,
    std::chrono::steady_clock::time_point now,
    const std::function<void(const std::string&)>& logError) {
  if (current == state.lastWritten) return HeartbeatWriteResult::kSkipped;

  static constexpr char kBeat[] = "ok\n";
  std::string errMsg;
  if (!atomic_file::write(path, kBeat, sizeof(kBeat) - 1, &errMsg)) {
    state.wasFailing = true;
    const bool neverLogged = state.lastErrorLog == std::chrono::steady_clock::time_point{};
    if (neverLogged || now - state.lastErrorLog >= std::chrono::seconds(60)) {
      state.lastErrorLog = now;
      const unsigned suppressed = state.failureCount;
      state.failureCount = 0;
      const std::string msg = "heartbeat: cannot write " + path + ": " + errMsg + " (" +
                              std::to_string(suppressed) + " since the last log)";
      if (logError) logError(msg);
      else logf("%s", msg.c_str());
    } else if (state.failureCount != std::numeric_limits<unsigned>::max()) {
      ++state.failureCount;
    }
    return HeartbeatWriteResult::kError;
  }
  if (state.wasFailing || state.lastErrorLog != std::chrono::steady_clock::time_point{}) {
    const std::string msg = "heartbeat: writing again (" + path + ")";
    if (logError) logError(msg);
    else SR_LOG(LogLevel::Info, "%s", msg.c_str());
    state.lastErrorLog = {};
    state.failureCount = 0;
    state.wasFailing = false;
  }
  state.lastWritten = current;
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
  state_ = HeartbeatState{};
  state_.lastWritten = std::numeric_limits<uint64_t>::max();  // sentinel: first beat always writes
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
  // start() seeds state_.lastWritten with the max sentinel so the first beat
  // always writes even before the first bump: if the payload wedges during
  // startup the file exists and then goes stale, instead of never appearing
  // (which sr-launch reads as "heartbeat disabled").
  const auto stopping = [this] {
    return stop_.load(std::memory_order_relaxed) || (running_ && !running_->load(std::memory_order_relaxed));
  };
  while (!stopping()) {
    writeHeartbeatIfAdvanced(path_, heartbeatValue(), state_, std::chrono::steady_clock::now(),
                             logError_);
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
