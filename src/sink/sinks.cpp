// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 ZackBeal
#include "sinks.hpp"

#include <arpa/inet.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <sys/socket.h>
#include <unistd.h>

#include <chrono>
#include <vector>

#include "../platform/platform.hpp"

namespace sr {

// ---------------------------------------------------------------- TcpDebugSink

bool TcpDebugSink::start(PcmPipeline& pipe) {
  listenFd_ = socket(AF_INET, SOCK_STREAM, 0);
  if (listenFd_ < 0) return false;
  int one = 1;
  setsockopt(listenFd_, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
  sockaddr_in addr{};
  addr.sin_family = AF_INET;
  addr.sin_port = htons(port_);
  if (inet_pton(AF_INET, bindAddress_.c_str(), &addr.sin_addr) != 1 ||
      bind(listenFd_, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) < 0 ||
      listen(listenFd_, 1) < 0) {
    logf("tcp-debug: bind/listen on %s:%u failed", bindAddress_.c_str(), port_);
    close(listenFd_);
    listenFd_ = -1;
    return false;
  }
  running_ = true;
  thread_ = std::thread(&TcpDebugSink::run, this, &pipe);
  logf("tcp-debug: listening on %s:%u", bindAddress_.c_str(), port_);
  return true;
}

void TcpDebugSink::stop() {
  if (!running_.exchange(false)) return;
  if (listenFd_ >= 0) {
    shutdown(listenFd_, SHUT_RDWR);
    close(listenFd_);
    listenFd_ = -1;
  }
  if (thread_.joinable()) thread_.join();
}

void TcpDebugSink::run(PcmPipeline* pipe) {
  using namespace std::chrono;
  const AudioFormat fmt = format();
  const size_t framesPerTick = fmt.sampleRate / 100;  // 10 ms, like a game audio tick
  std::vector<int16_t> buf(framesPerTick * 2);

  while (running_) {
    int fd = accept(listenFd_, nullptr, nullptr);
    if (fd < 0) continue;
    int one = 1;
    setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
    logf("tcp-debug: client connected");

    auto next = steady_clock::now();
    while (running_) {
      pipe->pull(buf.data(), framesPerTick);
      const ssize_t want = static_cast<ssize_t>(buf.size() * sizeof(int16_t));
      if (send(fd, buf.data(), want, 0) != want) break;
      next += milliseconds(10);
      std::this_thread::sleep_until(next);
    }
    close(fd);
    logf("tcp-debug: client disconnected");
  }
}

// ---------------------------------------------------- NotificationMetadataSink

void NotificationMetadataSink::onNowPlaying(const NowPlaying& np) {
  if (np.title.empty()) return;  // cleared (idle): nothing to announce
  notify("\xE2\x99\xAB " + np.title + " \xE2\x80\x94 " + np.artist);  // ♫ title — artist
}

}  // namespace sr
