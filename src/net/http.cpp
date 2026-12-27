// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 ZackBeal
#include "http.hpp"

#include <arpa/inet.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <sys/socket.h>
#include <strings.h>
#include <unistd.h>

#include <algorithm>
#include <cctype>
#include <cerrno>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <random>

#include "../platform/platform.hpp"
#include "tls.hpp"

namespace sr::net {

uint32_t rnd32() {
  static std::mutex mu;
  static std::mt19937 g{std::random_device{}()};
  std::lock_guard<std::mutex> l(mu);
  return g();
}

int tcpConnect(uint32_t ipv4 /* network order */, uint16_t port, int timeoutMs) {
  const int fd = socket(AF_INET, SOCK_STREAM, 0);
  if (fd < 0) return -1;
  sockaddr_in a{};
  a.sin_family = AF_INET;
  a.sin_port = htons(port);
  a.sin_addr.s_addr = ipv4;
  timeval tv{timeoutMs / 1000, (timeoutMs % 1000) * 1000};
  setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof tv);
  setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);
  // SO_SNDTIMEO does not bound connect() on the PS5 (an unanswered SYN waits ~75 s),
  // so connect non-blocking and wait with poll.
  const int fl = fcntl(fd, F_GETFL, 0);
  if (fl < 0) {
    const int e = errno;
    logf("http: tcpConnect fcntl(F_GETFL) failed: %s", std::strerror(e));
    close(fd);
    errno = e;
    return -1;
  }
  if (fcntl(fd, F_SETFL, fl | O_NONBLOCK) < 0) {
    const int e = errno;
    logf("http: tcpConnect fcntl(F_SETFL) failed: %s", std::strerror(e));
    close(fd);
    errno = e;
    return -1;
  }
  if (connect(fd, reinterpret_cast<sockaddr*>(&a), sizeof a)) {
    int err = errno;
    if (err == EINPROGRESS) {
      pollfd pf{fd, POLLOUT, 0};
      const int pr = poll(&pf, 1, timeoutMs);
      socklen_t el = sizeof err;
      if (pr <= 0) err = ETIMEDOUT;
      else if (getsockopt(fd, SOL_SOCKET, SO_ERROR, &err, &el)) err = errno;
    }
    if (err) {
      (void)fcntl(fd, F_SETFL, fl);
      close(fd);
      errno = err;
      return -1;
    }
  }
  if (fcntl(fd, F_SETFL, fl) < 0) {
    const int e = errno;
    logf("http: tcpConnect restoring fcntl(F_SETFL) failed: %s", std::strerror(e));
    close(fd);
    errno = e;
    return -1;
  }
  int one = 1;
  setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof one);
  return fd;
}

bool sendAll(int fd, const void* p, size_t n) {
  const auto* c = static_cast<const uint8_t*>(p);
  while (n) {
    const ssize_t w = send(fd, c, n, MSG_NOSIGNAL);
    if (w < 0 && errno == EINTR) continue;  // retry without extending any caller deadline
    if (w <= 0) return false;
    c += w;
    n -= size_t(w);
  }
  return true;
}

bool sendAllBounded(int fd, const void* p, size_t n, uint32_t timeoutMs,
                    const std::atomic<bool>* running) {
  const auto* c = static_cast<const uint8_t*>(p);
  const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeoutMs);
  while (n) {
    if (running && !running->load(std::memory_order_relaxed)) return false;
    const auto now = std::chrono::steady_clock::now();
    if (now >= deadline) {
      errno = ETIMEDOUT;
      return false;
    }
    const ssize_t w = send(fd, c, n, MSG_NOSIGNAL | MSG_DONTWAIT);
    if (w > 0) {
      c += w;
      n -= size_t(w);
      continue;
    }
    if (w < 0 && errno == EINTR) continue;
    if (w < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
      const auto leftMs =
          std::chrono::duration_cast<std::chrono::milliseconds>(deadline - now).count();
      int waitMs = leftMs > 100 ? 100 : int(leftMs);  // short slices keep `running` responsive
      if (waitMs < 1) waitMs = 1;
      pollfd pf{fd, POLLOUT, 0};
      const int pr = poll(&pf, 1, waitMs);
      if (pr < 0) {
        if (errno == EINTR) continue;
        return false;
      }
      if (pr == 0) continue;
      if (pf.revents & (POLLERR | POLLHUP | POLLNVAL)) return false;
      continue;
    }
    if (w == 0) return false;
    return false;
  }
  return true;
}

// A-record lookup against `server` (IPv4 string). Returns every address (empty on failure).
std::vector<uint32_t> dnsAll(const std::string& server, const std::string& name) {
  in_addr lit{};
  if (inet_pton(AF_INET, name.c_str(), &lit) == 1) return {lit.s_addr};
  uint8_t q[512];
  size_t n = 12;
  const uint16_t id = uint16_t(rnd32());
  std::memset(q, 0, 12);
  q[0] = id >> 8, q[1] = id & 0xff, q[2] = 1, q[5] = 1;
  size_t p = 0;
  while (p < name.size()) {
    const size_t dot = name.find('.', p);
    const size_t l = (dot == std::string::npos ? name.size() : dot) - p;
    if (!l || l > 63 || n + l + 6 > sizeof q) return {};
    q[n++] = uint8_t(l);
    std::memcpy(q + n, name.data() + p, l);
    n += l;
    p += l + 1;
  }
  q[n++] = 0, q[n++] = 0, q[n++] = 1, q[n++] = 0, q[n++] = 1;
  const int fd = socket(AF_INET, SOCK_DGRAM, 0);
  if (fd < 0) return {};
  sockaddr_in a{};
  a.sin_family = AF_INET;
  a.sin_port = htons(53);
  inet_pton(AF_INET, server.c_str(), &a.sin_addr);
  std::vector<uint32_t> out;
  for (int attempt = 0; attempt < 3 && out.empty(); ++attempt) {
    sendto(fd, q, n, 0, reinterpret_cast<sockaddr*>(&a), sizeof a);
    pollfd pf{fd, POLLIN, 0};
    if (poll(&pf, 1, 2000) <= 0) continue;
    uint8_t r[1500];
    sockaddr_in from{};
    socklen_t fromlen = sizeof from;
    const ssize_t rl = recvfrom(fd, r, sizeof r, 0, reinterpret_cast<sockaddr*>(&from), &fromlen);
    if (rl < 12) continue;
    // Accept only the server we asked, a response (QR set), matching ID, RCODE 0.
    if (from.sin_addr.s_addr != a.sin_addr.s_addr || from.sin_port != a.sin_port) continue;
    if (r[0] != q[0] || r[1] != q[1]) continue;
    if (!(r[2] & 0x80)) continue;
    if (r[3] & 0xf) continue;
    const int an = r[6] << 8 | r[7];
    size_t o = n;
    for (int i = 0; i < an && o + 12 <= size_t(rl); ++i) {
      while (o < size_t(rl) && r[o] && !(r[o] & 0xc0)) o += r[o] + 1u;
      o += o < size_t(rl) && (r[o] & 0xc0) ? 2 : 1;
      if (o + 10 > size_t(rl)) break;
      const int type = r[o] << 8 | r[o + 1], len = r[o + 8] << 8 | r[o + 9];
      o += 10;
      if (type == 1 && len == 4 && o + 4 <= size_t(rl)) {
        uint32_t ip;
        std::memcpy(&ip, r + o, 4);
        out.push_back(ip);
      }
      o += size_t(len);
    }
  }
  close(fd);
  return out;
}
uint32_t dnsA(const std::string& server, const std::string& name) {
  const auto v = dnsAll(server, name);
  return v.empty() ? 0 : v[0];
}

bool parseUrl(const std::string& url, Url& u) {
  size_t hs;
  if (url.rfind("http://", 0) == 0) u.https = false, u.port = 80, hs = 7;
  else if (url.rfind("https://", 0) == 0) u.https = true, u.port = 443, hs = 8;
  else return false;
  const size_t slash = url.find('/', hs);
  std::string host = url.substr(hs, slash == std::string::npos ? std::string::npos : slash - hs);
  u.path = slash == std::string::npos ? "/" : url.substr(slash);
  const size_t colon = host.find(':');
  if (colon != std::string::npos) {
    const char* s = host.c_str() + colon + 1;
    char* end = nullptr;
    errno = 0;
    const long p = std::strtol(s, &end, 10);
    if (errno || !end || end == s || *end != '\0' || p <= 0 || p > 65535) return false;
    u.port = uint16_t(p), host.resize(colon);
  }
  u.host = host;
  return !host.empty();
}

std::string resolveLocation(const Url& from, const std::string& loc) {
  if (loc.rfind("http://", 0) == 0 || loc.rfind("https://", 0) == 0) return loc;
  if (loc.rfind("//", 0) == 0) return (from.https ? "https:" : "http:") + loc;
  std::string base = std::string(from.https ? "https://" : "http://") + from.host;
  if ((from.https && from.port != 443) || (!from.https && from.port != 80)) base += ":" + std::to_string(from.port);
  return base + (loc.empty() || loc[0] != '/' ? "/" : "") + loc;
}

bool parseResponse(const std::vector<uint8_t>& raw, int& status, std::string& location, std::vector<uint8_t>& body) {
  status = 0, location.clear(), body.clear();
  if (raw.size() < 12 || std::memcmp(raw.data(), "HTTP/", 5)) return false;
  static const uint8_t sep[] = {'\r', '\n', '\r', '\n'};
  const auto end = std::search(raw.begin(), raw.end(), sep, sep + 4);
  if (end == raw.end()) return false;
  const std::string head(raw.begin(), end);
  const size_t sp = head.find(' ');
  if (sp == std::string::npos) return false;
  status = std::atoi(head.c_str() + sp + 1);
  for (size_t p = head.find("\r\n"); p != std::string::npos;) {
    const size_t q = head.find("\r\n", p + 2);
    const std::string line = head.substr(p + 2, q == std::string::npos ? std::string::npos : q - p - 2);
    if (line.size() > 9 && strncasecmp(line.c_str(), "location:", 9) == 0) {
      size_t v = 9;
      while (v < line.size() && line[v] == ' ') ++v;
      location = line.substr(v);
    }
    p = q;
  }
  body.assign(end + 4, raw.end());
  return true;
}

namespace {
// A complete-enough HTTP reply: the headers are present, and when a
// non-chunked Content-Length is given, the body has not been truncated.
bool httpReplyComplete(const std::string& host, const std::vector<uint8_t>& raw, std::string& why) {
  static const uint8_t sep[] = {'\r', '\n', '\r', '\n'};
  const auto end = std::search(raw.begin(), raw.end(), sep, sep + 4);
  if (end == raw.end()) {
    why = host + ": incomplete HTTP headers";
    return false;
  }
  const size_t hdrEnd = size_t(end - raw.begin());
  const std::string head(raw.begin(), end);
  bool hasCl = false, chunked = false;
  unsigned long long cl = 0;
  for (size_t p = head.find("\r\n"); p != std::string::npos;) {
    const size_t q = head.find("\r\n", p + 2);
    const std::string line = head.substr(p + 2, q == std::string::npos ? std::string::npos : q - p - 2);
    if (line.size() >= 15 && strncasecmp(line.c_str(), "content-length:", 15) == 0) {
      const char* s = line.c_str() + 15;
      while (*s == ' ' || *s == '\t') ++s;
      char* e = nullptr;
      errno = 0;
      const unsigned long long n = std::strtoull(s, &e, 10);
      if (*s != '-' && e != s && errno != ERANGE) {
        while (*e == ' ' || *e == '\t') ++e;
        if (*e == '\0') hasCl = true, cl = n;
      }
    } else if (line.size() >= 18 && strncasecmp(line.c_str(), "transfer-encoding:", 18) == 0) {
      std::string v = line.substr(18);
      for (auto& c : v) c = char(std::tolower(static_cast<unsigned char>(c)));
      if (v.find("chunked") != std::string::npos) chunked = true;
    }
    p = q;
  }
  if (hasCl && !chunked) {
    const size_t bodyLen = raw.size() - (hdrEnd + 4);
    if (bodyLen < cl) {
      why = host + ": truncated reply (" + std::to_string(bodyLen) + " of " + std::to_string(cl) + " bytes)";
      return false;
    }
  }
  return true;
}

// One request to one URL, every address the name has (two rounds, 4 s connect timeout each).
bool fetchOnce(const std::string& dns, const Url& u, const HttpOptions& o, std::vector<uint8_t>& raw, std::string& why) {
  const std::string req = "GET " + u.path + " HTTP/1.0\r\nHost: " + u.host + "\r\nUser-Agent: " + o.userAgent +
                          "\r\nAccept: */*\r\nConnection: close\r\n\r\n";
  for (int round = 0; round < 2; ++round) {
    const auto ips = dnsAll(dns, u.host);
    if (ips.empty()) {
      why = "cannot resolve " + u.host;
      continue;
    }
    for (size_t i = 0; i < ips.size() && i < 4; ++i) {
      char ipt[INET_ADDRSTRLEN] = {};
      inet_ntop(AF_INET, &ips[i], ipt, sizeof ipt);
      const int fd = tcpConnect(ips[i], u.port, 4000);
      if (fd < 0) {
        why = u.host + ": connect " + ipt + " errno " + std::to_string(errno);
        continue;
      }
      raw.clear();
      bool ok;
      bool recvTimedOut = false;
      if (u.https) {
        ok = tls::exchange(fd, u.host, o.caFile, req, raw, why);
      } else {
        ok = sendAll(fd, req.data(), req.size());
        if (!ok) why = u.host + ": send failed";
        else {
          uint8_t buf[16384];
          for (;;) {
            if (raw.size() >= (8u << 20)) break;
            const ssize_t r = recv(fd, buf, sizeof buf, 0);
            if (r > 0) {
              raw.insert(raw.end(), buf, buf + r);
              continue;
            }
            if (r == 0) break;
            if (errno == EINTR) continue;
            if (errno == EAGAIN || errno == EWOULDBLOCK) recvTimedOut = true;
            else why = u.host + ": recv failed errno " + std::to_string(errno);
            ok = false;
            break;
          }
        }
      }
      close(fd);
      if (recvTimedOut) {
        why = u.host + " (" + ipt + "): recv timed out";
        continue;
      }
      if (ok && raw.size() >= 12) {
        if (httpReplyComplete(u.host, raw, why)) return true;
        ok = false;
      }
      if (ok) why = u.host + " (" + ipt + ") sent no reply";
    }
  }
  return false;
}
}  // namespace

std::vector<uint8_t> httpGet(const std::string& dns, const std::string& url, const HttpOptions& o) {
  if (o.status) *o.status = 0;
  std::string cur = url, why;
  for (int hop = 0; hop <= o.redirects; ++hop) {
    Url u;
    if (!parseUrl(cur, u)) return {};
    if (u.https && o.caFile.empty()) u.https = false, u.port = u.port == 443 ? 80 : u.port;  // no TLS asked for: as before
    std::vector<uint8_t> raw, body;
    if (o.status) *o.status = 0;  // a hop that doesn't answer = no answer (not the redirect before it)
    if (!fetchOnce(dns, u, o, raw, why)) break;
    int status = 0;
    std::string loc;
    if (!parseResponse(raw, status, loc, body)) {
      why = u.host + ": not an HTTP reply";
      break;
    }
    if (o.status) *o.status = status;
    if (status == 200) return body;
    if (status >= 300 && status < 400 && !loc.empty() && hop < o.redirects) {
      cur = resolveLocation(u, loc);
      continue;
    }
    if (status != 404) why = u.host + " answered " + std::to_string(status);  // 404 = an answer (nothing there)
    else return {};
    break;
  }
  if (!why.empty()) logf("http: %s", why.c_str());
  return {};
}

}  // namespace sr::net
