// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 ZackBeal
#include "airplay/dacp.hpp"

#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cstring>
#include <utility>

#include "../platform/platform.hpp"
#include "mdns/mdns.hpp"

namespace sr::airplay {
namespace {

#ifdef MSG_NOSIGNAL
constexpr int kSendFlags = MSG_NOSIGNAL;
#else
constexpr int kSendFlags = 0;
#endif

constexpr int kPollSliceMs = 50;
constexpr size_t kQueueCap = 4;
constexpr int kCommandMaxAgeMs = 1500;

// Milliseconds until a queued command expires, clamped to >= 0.
long long remainingCommandMs(std::chrono::steady_clock::time_point enqueuedAt) {
  const long long elapsedMs = std::chrono::duration_cast<std::chrono::milliseconds>(
                                  std::chrono::steady_clock::now() - enqueuedAt)
                                  .count();
  const long long remainingMs = static_cast<long long>(kCommandMaxAgeMs) - elapsedMs;
  return remainingMs > 0 ? remainingMs : 0;
}

int clampTimeoutMs(int v, int fallback) { return v > 0 ? v : fallback; }

std::string_view trimSpaceTab(std::string_view s) {
  while (!s.empty() && (s.front() == ' ' || s.front() == '\t')) s.remove_prefix(1);
  while (!s.empty() && (s.back() == ' ' || s.back() == '\t')) s.remove_suffix(1);
  return s;
}

bool isValidDacpId(std::string_view s) {
  if (s.empty() || s.size() > 32) return false;
  for (char c : s) {
    const bool ok = (c >= '0' && c <= '9') || (c >= 'A' && c <= 'F') || (c >= 'a' && c <= 'f');
    if (!ok) return false;
  }
  return true;
}

bool isValidActiveRemote(std::string_view s) {
  if (s.empty() || s.size() > 16) return false;
  for (char c : s) {
    if (c < '0' || c > '9') return false;
  }
  return true;
}

bool isValidCommand(std::string_view s) {
  if (s.empty() || s.size() > 32) return false;
  for (char c : s) {
    const bool ok = (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '_' || c == '-';
    if (!ok) return false;
  }
  return true;
}

bool equalCaseInsensitive(std::string_view a, std::string_view b) {
  if (a.size() != b.size()) return false;
  for (size_t i = 0; i < a.size(); ++i) {
    char x = a[i];
    char y = b[i];
    if (x >= 'A' && x <= 'Z') x = static_cast<char>(x - 'A' + 'a');
    if (y >= 'A' && y <= 'Z') y = static_cast<char>(y - 'A' + 'a');
    if (x != y) return false;
  }
  return true;
}

std::string serviceName(const std::string& dacpId) {
  return "iTunes_Ctrl_" + dacpId + "._dacp._tcp.local";
}

// The four network-order bytes of a peerNet (s_addr form) value.
std::array<uint8_t, 4> peerBytes(uint32_t peerNet) {
  std::array<uint8_t, 4> b{};
  std::memcpy(b.data(), &peerNet, sizeof b);
  return b;
}

std::string dottedQuad(uint32_t peerNet) {
  const std::array<uint8_t, 4> b = peerBytes(peerNet);
  std::string out;
  for (size_t i = 0; i < b.size(); ++i) {
    if (i != 0) out.push_back('.');
    out += std::to_string(b[i]);
  }
  return out;
}

// One poll wait in bounded slices, returning early when stop is requested
// or the aborted() probe (session generation changed) says so.
bool waitReady(int fd, short events, int timeoutMs, const std::atomic<bool>& stopping,
               const std::function<bool()>& aborted, int& pollResult) {
  pollResult = 0;
  const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeoutMs);
  while (!stopping.load() && !aborted()) {
    const long long remainingMs =
        std::chrono::duration_cast<std::chrono::milliseconds>(deadline -
                                                              std::chrono::steady_clock::now())
            .count();
    if (remainingMs <= 0) return false;
    const int sliceMs =
        static_cast<int>(std::min<long long>(kPollSliceMs, remainingMs));
    pollfd pf{};
    pf.fd = fd;
    pf.events = events;
    const int pr = ::poll(&pf, 1, sliceMs);
    if (pr > 0) {
      pollResult = pr;
      return true;
    }
    if (pr < 0 && errno != EINTR) return false;
    if (std::chrono::steady_clock::now() >= deadline) return false;
  }
  return false;
}

enum class ConnectOutcome { Connected, Refused, Failed, Aborted };

struct ConnectResult {
  ConnectOutcome outcome = ConnectOutcome::Failed;
  int fd = -1;
};

// Non-blocking connect in 50 ms poll slices (an unanswered SYN is not
// bounded by SO_SNDTIMEO). ECONNREFUSED is reported distinctly: the
// resolved port is stale and must be dropped by the caller.
ConnectResult connectWithTimeout(uint32_t peerNet, uint16_t port, int timeoutMs,
                                 const std::atomic<bool>& stopping,
                                 const std::function<bool()>& aborted) {
  ConnectResult result;
  const int fd = ::socket(AF_INET, SOCK_STREAM, 0);
  if (fd < 0) return result;
  result.fd = fd;

  sockaddr_in addr{};
  addr.sin_family = AF_INET;
  addr.sin_port = htons(port);
  addr.sin_addr.s_addr = peerNet;

  const int fl = ::fcntl(fd, F_GETFL, 0);
  if (fl < 0 || ::fcntl(fd, F_SETFL, fl | O_NONBLOCK) < 0) return result;

  if (::connect(fd, reinterpret_cast<sockaddr*>(&addr), sizeof addr) != 0) {
    if (errno != EINPROGRESS) {
      result.outcome = errno == ECONNREFUSED ? ConnectOutcome::Refused : ConnectOutcome::Failed;
      return result;
    }
    int pollResult = 0;
    if (!waitReady(fd, POLLOUT, timeoutMs, stopping, aborted, pollResult)) {
      result.outcome =
          (stopping.load() || aborted()) ? ConnectOutcome::Aborted : ConnectOutcome::Failed;
      return result;
    }
    int err = 0;
    socklen_t elen = sizeof err;
    if (::getsockopt(fd, SOL_SOCKET, SO_ERROR, &err, &elen) != 0) {
      result.outcome = ConnectOutcome::Failed;
      return result;
    }
    if (err != 0) {
      result.outcome = err == ECONNREFUSED ? ConnectOutcome::Refused : ConnectOutcome::Failed;
      return result;
    }
  }
  result.outcome = ConnectOutcome::Connected;
  return result;
}

bool sendAllSlices(int fd, const std::string& data, int timeoutMs,
                   const std::atomic<bool>& stopping, const std::function<bool()>& aborted) {
  size_t sent = 0;
  const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeoutMs);
  while (sent < data.size()) {
    if (stopping.load() || aborted()) return false;
    if (std::chrono::steady_clock::now() >= deadline) return false;
    const ssize_t n = ::send(fd, data.data() + sent, data.size() - sent, kSendFlags);
    if (n > 0) {
      sent += static_cast<size_t>(n);
      continue;
    }
    if (n < 0 && errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR) return false;
    const long long remainingMs =
        std::chrono::duration_cast<std::chrono::milliseconds>(deadline -
                                                              std::chrono::steady_clock::now())
            .count();
    if (remainingMs <= 0) return false;
    if (std::chrono::steady_clock::now() >= deadline) return false;
    int pollResult = 0;
    if (!waitReady(fd, POLLOUT, static_cast<int>(remainingMs), stopping, aborted, pollResult)) {
      return false;
    }
  }
  return true;
}

// Parse only the 3-digit code from a status line such as
// "HTTP/1.1 204 No Content". Returns -1 when the line is not a
// recognisable HTTP status line, so raw peer text is never logged.
int parseHttpStatusCode(std::string_view line) {
  if (line.rfind("HTTP/", 0) != 0) return -1;
  const size_t sp = line.find(' ');
  if (sp == std::string_view::npos || sp + 3 >= line.size()) return -1;
  int code = 0;
  for (size_t i = 1; i <= 3; ++i) {
    const char c = line[sp + i];
    if (c < '0' || c > '9') return -1;
    code = code * 10 + (c - '0');
  }
  return code;
}

// Read until the end of the status line, connection close, the 512 byte
// cap, or the timeout. Returns the sanitized status line (printable
// ASCII only, truncated); empty means nothing usable arrived.
std::string recvStatusLine(int fd, int timeoutMs, const std::atomic<bool>& stopping,
                           const std::function<bool()>& aborted) {
  std::string raw;
  const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeoutMs);
  while (raw.size() < 512 && raw.find('\n') == std::string::npos) {
    if (stopping.load() || aborted()) break;
    char buf[128];
    const ssize_t n = ::recv(fd, buf, sizeof buf, 0);
    if (n > 0) {
      raw.append(buf, static_cast<size_t>(n));
      continue;
    }
    if (n == 0) break;
    if (errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR) break;
    if (std::chrono::steady_clock::now() >= deadline) break;
    int pollResult = 0;
    const long long remainingMs =
        std::chrono::duration_cast<std::chrono::milliseconds>(deadline -
                                                              std::chrono::steady_clock::now())
            .count();
    if (remainingMs <= 0) break;
    if (!waitReady(fd, POLLIN, static_cast<int>(remainingMs), stopping, aborted, pollResult)) {
      break;
    }
  }
  const size_t eol = raw.find_first_of("\r\n");
  std::string line = eol == std::string::npos ? raw : raw.substr(0, eol);
  for (char& c : line) {
    if (c < 32 || c > 126) c = '?';
  }
  if (line.size() > 80) line.resize(80);
  return line;
}

}  // namespace

DacpClient::DacpClient(DacpConfig cfg) : cfg_(cfg) {
  cfg_.connectTimeoutMs = clampTimeoutMs(cfg_.connectTimeoutMs, 500);
  cfg_.ioTimeoutMs = clampTimeoutMs(cfg_.ioTimeoutMs, 500);
  cfg_.queryRetryMs = cfg_.queryRetryMs > 0 ? cfg_.queryRetryMs : 500;
  cfg_.maxQueryRetries = cfg_.maxQueryRetries > 0 ? cfg_.maxQueryRetries : 0;
}

DacpClient::~DacpClient() { stop(); }

void DacpClient::setCallbacks(QueryFn onQuery, ReadyFn onReady) {
  std::lock_guard<std::mutex> lk(mu_);
  onQuery_ = std::move(onQuery);
  onReady_ = std::move(onReady);
}

void DacpClient::start() {
  std::lock_guard<std::mutex> life(lifecycleMu_);
  if (worker_.joinable() && worker_.get_id() == std::this_thread::get_id()) return;
  {
    std::lock_guard<std::mutex> lk(mu_);
    if (running_) return;
    running_ = true;
  }
  if (worker_.joinable()) worker_.join();
  stopping_.store(false);
  try {
    worker_ = std::thread(&DacpClient::runWorker, this);
  } catch (...) {
    std::lock_guard<std::mutex> lk(mu_);
    running_ = false;
    stopping_.store(true);
  }
}

void DacpClient::stop() {
  std::lock_guard<std::mutex> life(lifecycleMu_);
  {
    std::lock_guard<std::mutex> lk(mu_);
    running_ = false;
  }
  stopping_.store(true);
  cv_.notify_all();
  if (worker_.joinable()) {
    if (worker_.get_id() == std::this_thread::get_id()) return;  // cannot join self
    worker_.join();
  }
}

void DacpClient::setSession(uint32_t peerNet, const std::string& dacpId,
                            const std::string& activeRemote, uint16_t portOverride) {
  if (peerNet == 0) return;
  const std::string_view id = trimSpaceTab(dacpId);
  const std::string_view remote = trimSpaceTab(activeRemote);
  if (!isValidDacpId(id) || !isValidActiveRemote(remote)) return;

  ReadyFn readyFn;
  bool fireReady = false;
  bool readyNow = false;
  {
    std::lock_guard<std::mutex> lk(mu_);
    const bool wasReady = ready_;
    if (sessionActive_ && peerNet_ == peerNet && equalCaseInsensitive(dacpId_, id)) {
      // Same sender session: keep the resolved port and the generation,
      // only refresh the remote token (and the port when overridden).
      dacpId_.assign(id);
      activeRemote_.assign(remote);
      if (portOverride != 0) port_ = portOverride;
    } else {
      ++sessionGen_;
      sessionActive_ = true;
      peerNet_ = peerNet;
      dacpId_.assign(id);
      activeRemote_.assign(remote);
      queue_.clear();
      port_ = portOverride;
      queriesSent_ = 0;
      hasLastQuery_ = false;
      lastQuery_ = {};
    }
    ready_ = sessionActive_ && port_ != 0;
    readyNow = ready_;
    fireReady = ready_ != wasReady;
    readyFn = onReady_;
  }
  cv_.notify_all();
  if (fireReady && readyFn) readyFn(readyNow);
}

void DacpClient::clearSession() {
  ReadyFn readyFn;
  bool fireReady = false;
  {
    std::lock_guard<std::mutex> lk(mu_);
    fireReady = ready_;
    ++sessionGen_;
    sessionActive_ = false;
    peerNet_ = 0;
    dacpId_.clear();
    activeRemote_.clear();
    port_ = 0;
    ready_ = false;
    queue_.clear();
    queriesSent_ = 0;
    hasLastQuery_ = false;
    lastQuery_ = {};
    readyFn = onReady_;
  }
  cv_.notify_all();
  if (fireReady && readyFn) readyFn(false);
}

void DacpClient::refresh() {
  {
    std::lock_guard<std::mutex> lk(mu_);
    if (!sessionActive_ || port_ != 0) return;
    queriesSent_ = 0;
    hasLastQuery_ = false;
  }
  cv_.notify_all();
}

void DacpClient::onMdnsResponse(const uint8_t* pkt, size_t len, uint32_t srcIpNet) {
  if (pkt == nullptr || len == 0) return;
  const mdns::ParsedResponse resp = mdns::parseResponse(pkt, len);

  std::string dacpId;
  uint32_t peerNet = 0;
  uint64_t gen = 0;
  {
    std::lock_guard<std::mutex> lk(mu_);
    if (!sessionActive_) return;
    dacpId = dacpId_;
    peerNet = peerNet_;
    gen = sessionGen_;
  }
  const std::string expected = serviceName(dacpId);

  for (const auto& srv : resp.srvs) {
    if (!mdns::dnsNameEquals(srv.name, expected)) continue;
    // Strict peer trust: only packets sourced from the peer itself are
    // accepted, even if they carry an A record naming the peer address.
    if (srcIpNet != peerNet) continue;

    if (srv.ttl == 0) {
      ReadyFn readyFn;
      bool fireReady = false;
      {
        std::lock_guard<std::mutex> lk(mu_);
        if (!sessionActive_ || sessionGen_ != gen) return;
        port_ = 0;
        queriesSent_ = 0;
        if (ready_) {
          ready_ = false;
          fireReady = true;
        }
        readyFn = onReady_;
      }
      cv_.notify_all();
      sr::logf("dacp: service gone");
      if (fireReady && readyFn) readyFn(false);
      return;
    }
    if (srv.port == 0) continue;

    ReadyFn readyFn;
    bool fireReady = false;
    {
      std::lock_guard<std::mutex> lk(mu_);
      if (!sessionActive_ || sessionGen_ != gen) return;
      port_ = srv.port;
      if (!ready_) {
        ready_ = true;
        fireReady = true;
      }
      readyFn = onReady_;
    }
    cv_.notify_all();
    sr::logf("dacp: resolved service port %u", static_cast<unsigned>(srv.port));
    if (fireReady && readyFn) readyFn(true);
    return;
  }
}

bool DacpClient::sendCommand(const std::string& cmd) {
  if (!isValidCommand(cmd)) return false;
  {
    std::lock_guard<std::mutex> lk(mu_);
    if (!sessionActive_) return false;
    if (queue_.size() >= kQueueCap) queue_.pop_front();
    queue_.push_back(QueuedCommand{cmd, std::chrono::steady_clock::now()});
  }
  cv_.notify_all();
  return true;
}

bool DacpClient::isReady() const {
  std::lock_guard<std::mutex> lk(mu_);
  return ready_;
}

uint16_t DacpClient::resolvedPort() const {
  std::lock_guard<std::mutex> lk(mu_);
  return sessionActive_ ? port_ : 0;
}

bool DacpClient::waitForResolvedPort(uint64_t gen, int timeoutMs, uint16_t& port,
                                     std::string& activeRemote, uint32_t& peerNet) {
  const auto deadline =
      std::chrono::steady_clock::now() + std::chrono::milliseconds(timeoutMs);
  while (!stopping_.load()) {
    const long long remainingMs =
        std::chrono::duration_cast<std::chrono::milliseconds>(deadline -
                                                              std::chrono::steady_clock::now())
            .count();
    if (remainingMs <= 0) break;
    const int sliceMs = static_cast<int>(std::min<long long>(kPollSliceMs, remainingMs));
    std::unique_lock<std::mutex> lk(mu_);
    cv_.wait_for(lk, std::chrono::milliseconds(sliceMs));
    if (stopping_.load()) return false;
    if (!sessionActive_ || sessionGen_ != gen) return false;
    if (port_ != 0) {
      port = port_;
      activeRemote = activeRemote_;
      peerNet = peerNet_;
      return true;
    }
  }
  if (stopping_.load()) return false;
  std::lock_guard<std::mutex> lk(mu_);
  if (!sessionActive_ || sessionGen_ != gen || port_ == 0) return false;
  port = port_;
  activeRemote = activeRemote_;
  peerNet = peerNet_;
  return true;
}

void DacpClient::runWorker() {
  const int queryRetryMs = cfg_.queryRetryMs;
  const int maxRetries = cfg_.maxQueryRetries;

  while (!stopping_.load()) {
    QueryFn queryFn;
    std::string queryName;
    uint32_t queryPeer = 0;
    bool doQuery = false;

    std::string cmd;
    std::chrono::steady_clock::time_point enqueuedAt{};
    uint16_t port = 0;
    std::string activeRemote;
    uint32_t peerNet = 0;
    uint64_t gen = 0;
    bool haveCmd = false;

    {
      std::unique_lock<std::mutex> lk(mu_);
      cv_.wait_for(lk, std::chrono::milliseconds(kPollSliceMs));
      if (stopping_.load()) break;
      if (!sessionActive_) continue;
      const auto now = std::chrono::steady_clock::now();
      // Drop stale queued commands instead of executing them late.
      while (!queue_.empty() && remainingCommandMs(queue_.front().enqueuedAt) <= 0) {
        queue_.pop_front();
      }
      if (!queue_.empty()) {
        cmd = queue_.front().cmd;
        enqueuedAt = queue_.front().enqueuedAt;
        queue_.pop_front();
        port = port_;
        activeRemote = activeRemote_;
        peerNet = peerNet_;
        gen = sessionGen_;
        haveCmd = true;
      } else if (port_ == 0 && queriesSent_ < maxRetries &&
                 (!hasLastQuery_ || now - lastQuery_ >= std::chrono::milliseconds(queryRetryMs))) {
        queryName = serviceName(dacpId_);
        queryPeer = peerNet_;
        queryFn = onQuery_;
        doQuery = true;
        ++queriesSent_;
        lastQuery_ = now;
        hasLastQuery_ = true;
      } else {
        continue;
      }
    }
    if (doQuery) {
      if (queryFn) queryFn(queryName, queryPeer);
      continue;
    }
    if (!haveCmd) continue;

    if (port == 0) {
      // No resolved port yet: prompt one immediate query (rate limited),
      // then give resolution a short window before trying again.
      {
        std::lock_guard<std::mutex> lk(mu_);
        const auto now = std::chrono::steady_clock::now();
        if (sessionActive_ && sessionGen_ == gen && queriesSent_ < maxRetries &&
            (!hasLastQuery_ || now - lastQuery_ >= std::chrono::milliseconds(200))) {
          queryName = serviceName(dacpId_);
          queryPeer = peerNet_;
          queryFn = onQuery_;
          doQuery = true;
          ++queriesSent_;
          lastQuery_ = now;
          hasLastQuery_ = true;
        }
      }
      if (doQuery && queryFn) queryFn(queryName, queryPeer);
      doQuery = false;

      // Wait at most 400 ms (and never past expiry) for resolution, then
      // drop the command rather than executing it late when the port resolves.
      const long long remainingMs = remainingCommandMs(enqueuedAt);
      if (remainingMs <= 0) continue;
      const int waitMs = static_cast<int>(std::min<long long>(400, remainingMs));
      if (!waitForResolvedPort(gen, waitMs, port, activeRemote, peerNet)) {
        if (stopping_.load()) break;
        continue;
      }
    }

    if (remainingCommandMs(enqueuedAt) <= 0) {
      continue;
    }
    {
      std::lock_guard<std::mutex> lk(mu_);
      if (stopping_.load()) break;
      if (!sessionActive_ || sessionGen_ != gen) continue;
      if (port_ == 0) continue;  // resolution lost again; drop this command
      port = port_;
      activeRemote = activeRemote_;
      peerNet = peerNet_;
    }
    executeCommand(cmd, peerNet, port, activeRemote, gen, enqueuedAt, 0);
  }
}

void DacpClient::executeCommand(const std::string& cmd, uint32_t peerNet, uint16_t port,
                                const std::string& activeRemote, uint64_t gen,
                                std::chrono::steady_clock::time_point enqueuedAt, int attempt) {
  const auto aborted = [this, gen]() {
    std::lock_guard<std::mutex> lk(mu_);
    return !sessionActive_ || sessionGen_ != gen;
  };

  const long long remainingBeforeConnectMs = remainingCommandMs(enqueuedAt);
  if (remainingBeforeConnectMs <= 0) return;
  const int connectMs =
      static_cast<int>(std::min<long long>(cfg_.connectTimeoutMs, remainingBeforeConnectMs));
  const ConnectResult conn = connectWithTimeout(peerNet, port, connectMs, stopping_, aborted);
  if (conn.fd < 0) {
    sr::logf("dacp: %s: connect failed", cmd.c_str());
    return;
  }
  const int fd = conn.fd;
  if (conn.outcome == ConnectOutcome::Aborted) {
    ::close(fd);
    return;
  }
  if (conn.outcome == ConnectOutcome::Refused) {
    ::close(fd);
    ReadyFn readyFn;
    QueryFn queryFn;
    std::string queryName;
    uint32_t queryPeer = 0;
    bool fireReady = false;
    bool doQuery = false;
    {
      std::lock_guard<std::mutex> lk(mu_);
      if (sessionActive_ && sessionGen_ == gen) {
        if (port_ == port) {
          port_ = 0;
          if (ready_) {
            ready_ = false;
            fireReady = true;
          }
        }
        readyFn = onReady_;
        if (attempt == 0) {
          queryName = serviceName(dacpId_);
          queryPeer = peerNet_;
          queryFn = onQuery_;
          doQuery = true;
          queriesSent_ = 1;
          lastQuery_ = std::chrono::steady_clock::now();
          hasLastQuery_ = true;
        }
      }
    }
    cv_.notify_all();
    sr::logf("dacp: %s: connection refused, port cleared", cmd.c_str());
    if (fireReady && readyFn) readyFn(false);
    if (attempt != 0) return;
    if (remainingCommandMs(enqueuedAt) <= 0) {
      return;
    }
    if (doQuery && queryFn) queryFn(queryName, queryPeer);
    // Never wait past expiry for the retry either; the recursive call
    // rechecks again before its connect and before its send.
    const long long remainingRetryMs = remainingCommandMs(enqueuedAt);
    if (remainingRetryMs <= 0) return;
    const int retryWaitMs = static_cast<int>(std::min<long long>(400, remainingRetryMs));
    uint16_t freshPort = 0;
    std::string freshRemote;
    uint32_t freshPeer = 0;
    if (!waitForResolvedPort(gen, retryWaitMs, freshPort, freshRemote, freshPeer)) return;
    if (remainingCommandMs(enqueuedAt) <= 0) {
      return;
    }
    executeCommand(cmd, freshPeer, freshPort, freshRemote, gen, enqueuedAt, attempt + 1);
    return;
  }
  if (conn.outcome != ConnectOutcome::Connected) {
    ::close(fd);
    sr::logf("dacp: %s: connect failed", cmd.c_str());
    return;
  }

#ifdef SO_NOSIGPIPE
  {
    int one = 1;
    ::setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof one);
  }
#endif

  std::string request = "GET /ctrl-int/1/" + cmd + " HTTP/1.1\r\n";
  request += "Host: " + dottedQuad(peerNet) + ":" + std::to_string(port) + "\r\n";
  request += "Active-Remote: " + activeRemote + "\r\n";
  request += "Connection: close\r\n\r\n";

  // A slow connect must never cause a request to be sent after expiry.
  // Cap the send deadline by the remaining command lifetime.
  const long long sendTimeoutMs =
      std::min<long long>(cfg_.ioTimeoutMs, remainingCommandMs(enqueuedAt));
  if (sendTimeoutMs <= 0) {
    ::close(fd);
    return;
  }
  if (!sendAllSlices(fd, request, static_cast<int>(sendTimeoutMs), stopping_, aborted)) {
    ::close(fd);
    if (!stopping_.load() && !aborted()) sr::logf("dacp: %s: send failed", cmd.c_str());
    return;
  }
  const std::string status = recvStatusLine(fd, cfg_.ioTimeoutMs, stopping_, aborted);
  ::close(fd);
  if (status.empty()) {
    if (!stopping_.load() && !aborted()) sr::logf("dacp: %s: no response", cmd.c_str());
  } else {
    const int code = parseHttpStatusCode(status);
    if (code >= 0) {
      sr::logf("dacp: %s -> HTTP %d", cmd.c_str(), code);
    } else {
      sr::logf("dacp: %s -> HTTP invalid", cmd.c_str());
    }
  }
}

}  // namespace sr::airplay
