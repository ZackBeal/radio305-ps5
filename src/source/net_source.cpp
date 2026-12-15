// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 ZackBeal
#include "net_source.hpp"

#include <arpa/inet.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>

#include <cerrno>
#include <cstring>
#include <string>

#include "../art/cover_art.hpp"
#include "../platform/platform.hpp"

namespace sr {

namespace {

enum class ReadStatus { Ok, Eof, Superseded };

// Reads exactly n bytes; Eof on EOF/error/stop, Superseded when a new client is
// pending on the listening socket (checked first, so a partial frame from the old
// client is discarded cleanly and never mixed with the new client's). Polls so
// `running` is honoured.
ReadStatus readFull(int ls, int fd, uint8_t* p, size_t n, const std::atomic<bool>& running) {
  while (n > 0) {
    pollfd pf[2] = {{ls, POLLIN, 0}, {fd, POLLIN, 0}};
    const int pr = poll(pf, 2, 250);
    if (!running) return ReadStatus::Eof;
    if (pr == 0) continue;
    if (pr < 0) {
      if (errno == EINTR) continue;
      return ReadStatus::Eof;
    }
    if (pf[0].revents & POLLIN) return ReadStatus::Superseded;
    if (pf[0].revents & (POLLERR | POLLHUP | POLLNVAL)) return ReadStatus::Eof;
    if (pf[1].revents & (POLLERR | POLLNVAL)) return ReadStatus::Eof;
    if (pf[1].revents & (POLLIN | POLLHUP)) {
      const ssize_t r = recv(fd, p, n, 0);
      if (r < 0 && errno == EINTR) continue;
      if (r <= 0) return ReadStatus::Eof;
      p += r;
      n -= size_t(r);
    }
  }
  return ReadStatus::Ok;
}

std::vector<std::string> splitLines(const std::vector<uint8_t>& b) {
  std::vector<std::string> out(1);
  for (uint8_t c : b) {
    if (c == '\n') out.emplace_back();
    else out.back().push_back(char(c));
  }
  return out;
}

}  // namespace

void NetSource::send(const char* line) {
  std::lock_guard<std::mutex> lk(fdMx_);
  if (clientFd_ >= 0) ::send(clientFd_, line, std::strlen(line), MSG_NOSIGNAL);
}

void NetSource::handle(uint8_t type, std::vector<uint8_t>& body, PcmPipeline& pipe) {
  switch (type) {
    case 1: {  // PCM
      if (muted) {
        carry_.clear();
        break;
      }
      const uint8_t* p = body.data();
      size_t n = body.size();
      if (!carry_.empty()) {
        joined_.assign(carry_.begin(), carry_.end());
        joined_.insert(joined_.end(), body.begin(), body.end());
        p = joined_.data();
        n = joined_.size();
      }
      const size_t whole = n / 4 * 4;
      // Live input: keep latency bounded (skips feel immediate, and a PC clock that
      // runs slightly fast can't build up delay). Drop whole chunks past ~250 ms.
      size_t took = 0;
      if (pipe.bufferedFrames() < kRate / 4) took = pipe.pushInput(p, whole);
      if (took < whole) dropped_ += (whole - took) / 4;
      carry_.assign(p + whole, p + n);
      break;
    }
    case 2: {  // META
      auto f = splitLines(body);
      f.resize(4);
      NowPlaying np{f[0], f[1], f[2], "", f[3], 0};
      logf("net: now playing: %s - %s", np.artist.c_str(), np.title.c_str());
      for (auto* m : meta_) m->onNowPlaying(np);
      break;
    }
    case 3: {  // COVER
      std::vector<uint8_t> rgba;
      std::string err;
      if (decodeCover(body.data(), body.size(), rgba, err)) {
        for (auto* m : meta_) m->onCoverArt(rgba);
      } else {
        logf("net: cover: %s", err.c_str());
      }
      break;
    }
    case 4:  // FLUSH (Soloist flushed its stream: a skip or a seek)
      carry_.clear();
      pipe.requestFlush();
      if (++flushes_ <= 20 || flushes_ % 100 == 0)
        logf("net: flush from the audio source (%llu so far): queued audio dropped", (unsigned long long)flushes_);
      break;
    case 5:  // STATE
      if (!body.empty())
        for (auto* m : meta_) m->onPlaybackState(body[0] != 0);
      break;
    default:
      break;  // unknown types are skipped (forward compatible)
  }
}

bool NetSource::serve(int ls, int fd, PcmPipeline& pipe, const std::atomic<bool>& running) {
  std::vector<uint8_t> body;
  uint8_t hdr[5];
  while (running) {
    const ReadStatus hs = readFull(ls, fd, hdr, 5, running);
    if (hs == ReadStatus::Superseded) return true;
    if (hs == ReadStatus::Eof) return false;
    uint32_t len;
    std::memcpy(&len, hdr + 1, 4);  // little-endian on both PS5 and x86
    if (len > kMaxFrame) {
      logf("net: frame too large (%u), dropping client", len);
      return false;
    }
    body.resize(len);
    if (len) {
      const ReadStatus bs = readFull(ls, fd, body.data(), len, running);
      if (bs == ReadStatus::Superseded) return true;
      if (bs == ReadStatus::Eof) return false;
    }
    handle(hdr[0], body, pipe);
  }
  return false;
}

void NetSource::run(PcmPipeline& pipe, const std::atomic<bool>& running) {
  const int ls = socket(AF_INET, SOCK_STREAM, 0);
  int one = 1;
  setsockopt(ls, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
  sockaddr_in a{};
  a.sin_family = AF_INET;
  a.sin_port = htons(port_);
  if (ls < 0 || inet_pton(AF_INET, bindAddress_.c_str(), &a.sin_addr) != 1 ||
      bind(ls, reinterpret_cast<sockaddr*>(&a), sizeof a) < 0 || listen(ls, 4) < 0) {
    logf("net: cannot listen on %s:%u", bindAddress_.c_str(), port_);
    if (ls >= 0) close(ls);
    return;
  }
  logf("net: waiting for audio on %s:%u", bindAddress_.c_str(), port_);
  while (running) {
    pollfd pf{ls, POLLIN, 0};
    const int pr = poll(&pf, 1, 250);
    if ((pr < 0 && errno != EINTR) || (pf.revents & (POLLERR | POLLHUP | POLLNVAL))) {
      logf("net: listen socket error, stopping");
      break;
    }
    if (pr <= 0) continue;
    sockaddr_in peer{};
    socklen_t pl = sizeof peer;
    const int fd = accept(ls, reinterpret_cast<sockaddr*>(&peer), &pl);
    if (fd < 0) {
      if (errno != EINTR && errno != EAGAIN && errno != EWOULDBLOCK && errno != ECONNABORTED)
        poll(nullptr, 0, 50);
      continue;
    }
    setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof one);
    char ip[INET_ADDRSTRLEN] = "?";
    inet_ntop(AF_INET, &peer.sin_addr, ip, sizeof ip);
    logf("net: bridge connected from %s", ip);
    {
      std::lock_guard<std::mutex> lk(fdMx_);
      clientFd_ = fd;
    }
    carry_.clear();
    pipe.requestFlush();
    const bool superseded = serve(ls, fd, pipe, running);
    {
      std::lock_guard<std::mutex> lk(fdMx_);
      clientFd_ = -1;
    }
    close(fd);
    carry_.clear();
    if (superseded) {
      logf("net: bridge superseded by a new connection (%llu frames dropped so far)",
           static_cast<unsigned long long>(dropped_.load()));
    } else {
      logf("net: bridge disconnected (%llu frames dropped so far)",
           static_cast<unsigned long long>(dropped_.load()));
    }
  }
  close(ls);
}

}  // namespace sr
