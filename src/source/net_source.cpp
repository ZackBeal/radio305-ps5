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
#include <chrono>
#include <cstring>
#include <string>

#include "../art/cover_art.hpp"
#include "../health_snapshot.hpp"
#include "../platform/log.hpp"
#include "../platform/platform.hpp"
#include "../platform/redact.hpp"

namespace sr {

namespace {

enum class ReadStatus { Ok, Eof, Superseded };

// Monotonic milliseconds, the clock SoloistLink's hang detection compares against.
uint64_t steadyMs() {
  return uint64_t(std::chrono::duration_cast<std::chrono::milliseconds>(
                      std::chrono::steady_clock::now().time_since_epoch())
                      .count());
}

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

// Peak |sample| over whole 4-byte stereo s16le frames (bytes not a multiple of 4 are ignored,
// like the PCM path). 0 for an empty span: digital silence.
int pcmPeak(const uint8_t* p, size_t bytes) {
  int peak = 0;
  for (size_t i = 0; i + 3 < bytes; i += 4) {
    int16_t l = 0, r = 0;
    std::memcpy(&l, p + i, sizeof l);
    std::memcpy(&r, p + i + 2, sizeof r);
    const int al = l < 0 ? -int(l) : int(l);
    const int ar = r < 0 ? -int(r) : int(r);
    if (al > peak) peak = al;
    if (ar > peak) peak = ar;
  }
  return peak;
}

}  // namespace

void NetSource::send(const char* line) {
  const size_t len = std::strlen(line);
  enum Result { Sent, WouldBlock, Failed, Truncated };
  Result res = Sent;
  int err = 0;
  {
    std::lock_guard<std::mutex> lk(fdMx_);
    if (clientFd_ < 0) return;
    ssize_t w;
    for (;;) {
      w = ::send(clientFd_, line, len, MSG_NOSIGNAL | MSG_DONTWAIT);
      if (w < 0 && errno == EINTR) continue;
      break;
    }
    if (w < 0) {
      err = errno;
      res = (err == EAGAIN || err == EWOULDBLOCK) ? WouldBlock : Failed;
    } else if (w > 0 && size_t(w) < len) {
      // A partial write would leave a truncated command prefix on the stream and desynchronise
      // the line protocol (Astra m5): invalidate the connection so the sender reconnects cleanly.
      // The server loop owns close(fd) and reaps it after shutdown wakes its reader.
      res = Truncated;
      ::shutdown(clientFd_, SHUT_RDWR);
      clientFd_ = -1;
    } else if (size_t(w) != len) {
      res = Failed;
      err = 0;  // zero-byte write: the rest is dropped with the command
    }
  }
  // MSG_DONTWAIT keeps the bridge protocol non-blocking while fdMx_ is held: a full send
  // buffer drops this tiny command cleanly instead of stalling the audio thread.
  if (res == WouldBlock)
    SR_LOGT(sr::LogLevel::Warn, 5000, "net: command send would block; dropped");
  else if (res == Failed)
    SR_LOGT(sr::LogLevel::Warn, 5000, "net: command send failed (errno %d); dropped", err);
  else if (res == Truncated)
    SR_LOGT(sr::LogLevel::Warn, 5000, "net: partial command write; connection dropped");
}

void NetSource::setTimingHook(TimingHook fn) const {
  std::lock_guard<std::mutex> lk(timingMx_);
  timingHook_ = std::move(fn);
}

void NetSource::fireTiming(const char* event, uint64_t atMs) const {
  TimingHook hook;
  {
    std::lock_guard<std::mutex> lk(timingMx_);
    hook = timingHook_;
  }
  if (hook) hook(event, atMs);  // called outside timingMx_: a logger must never block accept/PCM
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
      // A valid PCM frame arrived (even if the pipeline is full and drops it): the audio side is
      // alive, which is what SoloistLink's silent-playing hang detection watches.
      if (whole > 0) {
        const uint64_t pcmMs = steadyMs();
        lastPcmArrivalMs_.store(pcmMs, std::memory_order_release);
        auto& vitals = sr::soloistVitals();
        vitals.lastPcmMs.store(pcmMs, std::memory_order_relaxed);
        // Peak/audio-active secondary signal (Issue #1): a wedged Soloist keeps writing
        // structurally valid but zero-filled frames, so lastPcmArrivalMs_ stays fresh and the
        // arrival detector never fires. Only real audio (or a fresh phone-side attenuation
        // report from AUDIO_SIGNAL, see case 6) advances lastActiveAudioMs_.
        const int peak = pcmPeak(p, whole);
        if (peak > kSilenceThreshold) {
          lastNonSilencePcmMs_.store(pcmMs, std::memory_order_release);
          nonSilenceSeen_.store(true, std::memory_order_release);
          lastActiveAudioMs_.store(pcmMs, std::memory_order_release);
          vitals.lastActiveAudioMs.store(pcmMs, std::memory_order_relaxed);
        } else if (audioSignalActive_) {
          // Astra m4: an AUDIO_SIGNAL report excuses post-gain silence only while it is fresh.
          // Once telemetry stops, continued zero-filled PCM must not suppress silence detection.
          const uint64_t sigMs = lastAudioSignalMs_.load(std::memory_order_acquire);
          if (sigMs != 0 && pcmMs >= sigMs && pcmMs - sigMs <= kAudioSignalFreshMs) {
            lastActiveAudioMs_.store(pcmMs, std::memory_order_release);
            vitals.lastActiveAudioMs.store(pcmMs, std::memory_order_relaxed);
          } else {
            audioSignalActive_ = false;  // stale telemetry no longer explains silent PCM
          }
        }
        if (flushPending_) {
          const uint64_t delta = pcmMs >= flushAtMs_ ? pcmMs - flushAtMs_ : 0;
          flushPending_ = false;
          vitals.lastFlushToPcmMs.store(delta, std::memory_order_relaxed);
          logDbg("net: flush=%llu flush-to-PCM=%llu ms", (unsigned long long)flushEpoch_,
                 (unsigned long long)delta);
        }
        // Fix D: event-site timing for the first PCM of this connection (before or after WS).
        if (!pcmTimedSinceAccept_) {
          pcmTimedSinceAccept_ = true;
          fireTiming("pcm-first", pcmMs);
        }
      }
      // Live input: keep latency bounded (skips feel immediate, and a PC clock that
      // runs slightly fast can't build up delay). Drop whole chunks past ~250 ms.
      size_t took = 0;
      if (pipe.bufferedFrames() < kRate / 4) took = pipe.pushInput(p, whole);
      if (took < whole) {
        const uint64_t d = (whole - took) / 4;
        dropped_ += d;
        pcmDropsTotal_ += d;
        sr::soloistVitals().pcmDropsTotal.store(pcmDropsTotal_, std::memory_order_relaxed);
      }
      {
        const uint64_t depth = pipe.bufferedFrames();
        sr::soloistVitals().pcmQDepth.store(static_cast<uint32_t>(depth), std::memory_order_relaxed);
        if (depth > pcmQMax_) {
          pcmQMax_ = depth;
          sr::soloistVitals().pcmQMax.store(static_cast<uint32_t>(pcmQMax_), std::memory_order_relaxed);
        }
      }
      carry_.assign(p + whole, p + n);
      break;
    }
    case 2: {  // META
      auto f = splitLines(body);
      f.resize(4);
      NowPlaying np{f[0], f[1], f[2], "", f[3], 0};
      logInfo("net: now playing: %s - %s", sr::redactTitle(np.artist, 40).c_str(),
              sr::redactTitle(np.title, 40).c_str());
      for (auto* m : meta_) m->onNowPlaying(np);
      break;
    }
    case 3: {  // COVER
      std::vector<uint8_t> rgba;
      std::string err;
      if (decodeCover(body.data(), body.size(), rgba, err)) {
        for (auto* m : meta_) m->onCoverArt(rgba);
      } else {
        logWarn("net: cover: %s", err.c_str());
      }
      break;
    }
    case 4: {  // FLUSH (Soloist flushed its stream: a skip or a seek)
      carry_.clear();
      pipe.requestFlush();
      ++flushEpoch_;
      flushAtMs_ = steadyMs();
      flushPending_ = true;
      sr::soloistVitals().flushEpoch.store(flushEpoch_, std::memory_order_relaxed);
      if (flushEpoch_ <= 20 || flushEpoch_ % 100 == 0)
        logDbg("net: flush=%llu from the audio source: queued audio dropped",
               (unsigned long long)flushEpoch_);
      break;
    }
    case 5:  // STATE
      if (!body.empty())
        for (auto* m : meta_) m->onPlaybackState(body[0] != 0);
      break;
    case 6: {  // SIGNAL: phone volume / pre-gain peak evidence
      if (body.size() >= 4) {
        const uint16_t pre = uint16_t(body[0]) | uint16_t(uint16_t(body[1]) << 8);
        const uint16_t gain = uint16_t(body[2]) | uint16_t(uint16_t(body[3]) << 8);
        const bool active = pre > uint16_t(kSilenceThreshold) || gain == 0;
        audioSignalActive_ = active;
        if (active) {
          const uint64_t ms = steadyMs();
          lastAudioSignalMs_.store(ms, std::memory_order_release);
          lastActiveAudioMs_.store(ms, std::memory_order_release);
          sr::soloistVitals().lastActiveAudioMs.store(ms, std::memory_order_relaxed);
        }
      }
      break;
    }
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
      logWarn("net: frame too large (%u), dropping client", len);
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
    logWarn("net: cannot listen on %s:%u", bindAddress_.c_str(), port_);
    if (ls >= 0) close(ls);
    return;
  }
  logInfo("net: waiting for audio on %s:%u", bindAddress_.c_str(), port_);
  while (running) {
    pollfd pf{ls, POLLIN, 0};
    const int pr = poll(&pf, 1, 250);
    if ((pr < 0 && errno != EINTR) || (pf.revents & (POLLERR | POLLHUP | POLLNVAL))) {
      logWarn("net: listen socket error, stopping");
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
    logInfo("net: bridge connected from %s", ip);
    // Evidence of life for the restart grace (separate from lastPcmArrivalMs_, which only valid
    // PCM advances): every accepted bridge connection stamps its own clock.
    const uint64_t acceptMs = steadyMs();
    lastBridgeAcceptMs_.store(acceptMs, std::memory_order_release);
    pcmTimedSinceAccept_ = false;
    // Fix D: event-site timing, so a bridge accepted before the WebSocket handshake is still
    // reported at its own time.
    fireTiming("bridge-accept", acceptMs);
    // `dropped_` is per connection: reset it here, after the previous session's disconnect
    // log line (emitted at the bottom of this loop), so each line reports the drops of the
    // session that just ended instead of the payload's lifetime total.
    dropped_.store(0, std::memory_order_relaxed);
    // The audible-PCM flag is per connection too; the lastNonSilencePcmMs_ / lastActiveAudioMs_
    // clocks are not reset (the silence grace uses the accept stamp, which is already refreshed
    // above). AUDIO_SIGNAL attenuation state and its freshness stamp are per connection.
    nonSilenceSeen_.store(false, std::memory_order_relaxed);
    audioSignalActive_ = false;
    lastAudioSignalMs_.store(0, std::memory_order_relaxed);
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
      logWarn("net: bridge superseded by a new connection (%llu frames dropped during this "
              "connection)",
              static_cast<unsigned long long>(dropped_.load()));
    } else {
      logWarn("net: bridge disconnected (%llu frames dropped during this connection)",
              static_cast<unsigned long long>(dropped_.load()));
    }
  }
  close(ls);
}

}  // namespace sr
