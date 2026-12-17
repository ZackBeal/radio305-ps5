// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 ZackBeal
#include "dlna/media_fetcher.hpp"

#include <arpa/inet.h>
#include <fcntl.h>
#include <netdb.h>
#include <netinet/in.h>
#include <poll.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <sys/types.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <cctype>
#include <cerrno>
#include <charconv>
#include <cstdint>
#include <cstring>
#include <string_view>
#include <utility>

namespace sr::dlna {
namespace {

constexpr size_t kMaxHeaderBytes = 64 * 1024;
constexpr size_t kScratchSize = 4096;
constexpr uint64_t kMaxChunkSize = 64ull * 1024 * 1024;  // sanity cap per chunk

std::string_view trim(std::string_view s) {
  while (!s.empty() && (s.front() == ' ' || s.front() == '\t')) s.remove_prefix(1);
  while (!s.empty() && (s.back() == ' ' || s.back() == '\t' || s.back() == '\r')) s.remove_suffix(1);
  return s;
}

std::string lower(std::string_view s) {
  std::string out(s);
  std::transform(out.begin(), out.end(), out.begin(),
                 [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
  return out;
}

bool hasBadChars(std::string_view s) {
  for (const char c : s) {
    const auto u = static_cast<unsigned char>(c);
    if (u <= ' ' || u == 0x7f) return true;
  }
  return false;
}

// Only "http://host[:port][/path]": default port 80, path "/" when absent.
// Anything else (https, ftp, no scheme, userinfo, bracketed literals,
// junk ports) is unsupported -- kept tight on purpose.
struct ParsedUrl {
  std::string host;
  std::string path;
  int port = 80;
};

bool parseHttpUrl(const std::string& url, ParsedUrl& u) {
  constexpr std::string_view kScheme = "http://";
  if (std::string_view(url).substr(0, kScheme.size()) != kScheme) return false;
  const std::string rest = url.substr(kScheme.size());
  const size_t slash = rest.find('/');
  const std::string authority = rest.substr(0, slash);
  u.path = slash == std::string::npos ? "/" : rest.substr(slash);
  if (authority.empty() || hasBadChars(authority) || hasBadChars(u.path)) return false;
  if (authority.find('@') != std::string::npos || authority.front() == '[') return false;
  const size_t colon = authority.find(':');
  if (colon == std::string::npos) {
    u.host = authority;
    u.port = 80;
  } else {
    if (authority.find(':', colon + 1) != std::string::npos) return false;
    const std::string_view digits(authority.data() + colon + 1, authority.size() - colon - 1);
    if (digits.empty()) return false;
    int port = 0;
    const auto [p, ec] = std::from_chars(digits.data(), digits.data() + digits.size(), port);
    if (ec != std::errc() || p != digits.data() + digits.size() || port < 1 || port > 65535) return false;
    u.host = authority.substr(0, colon);
    u.port = port;
  }
  return !u.host.empty();
}

// Find the header/body split: the double-CRLF terminator, with an LF-only
// ("\n\n") fallback. headerLen excludes the terminator; bodyStart is where
// the body begins.
bool findHeaderEnd(const std::string& buf, size_t& headerLen, size_t& bodyStart) {
  size_t p = buf.find("\r\n\r\n");
  if (p != std::string::npos) {
    headerLen = p;
    bodyStart = p + 4;
    return true;
  }
  p = buf.find("\n\n");
  if (p != std::string::npos) {
    headerLen = p;
    bodyStart = p + 2;
    return true;
  }
  return false;
}

// Parse the status line and the headers we care about. On success fills
// `status` (and `chunked` for Transfer-Encoding) and returns true; on a
// malformed status line or Content-Length, sets `why` and returns false.
bool parseHead(std::string_view head, FetchStatus& status, bool& chunked, std::string& why) {
  chunked = false;
  const size_t lineEnd = head.find('\n');
  std::string_view statusLine = head.substr(0, lineEnd);
  if (!statusLine.empty() && statusLine.back() == '\r') statusLine.remove_suffix(1);
  if (statusLine.substr(0, 5) != "HTTP/") {
    why = "bad response";
    return false;
  }
  const size_t sp = statusLine.find(' ');
  if (sp == std::string_view::npos) {
    why = "bad response";
    return false;
  }
  int code = 0;
  const auto [p, ec] = std::from_chars(statusLine.data() + sp + 1, statusLine.data() + statusLine.size(), code);
  if (ec != std::errc() || p == statusLine.data() + sp + 1 || code < 100 || code > 999) {
    why = "bad response";
    return false;
  }
  status.code = code;

  bool haveType = false, haveLength = false;
  size_t pos = lineEnd == std::string_view::npos ? head.size() : lineEnd + 1;
  while (pos < head.size()) {
    const size_t end = head.find('\n', pos);
    std::string_view line = head.substr(pos, end == std::string_view::npos ? std::string_view::npos : end - pos);
    pos = end == std::string_view::npos ? head.size() : end + 1;
    if (!line.empty() && line.back() == '\r') line.remove_suffix(1);
    if (line.empty()) break;
    const size_t colon = line.find(':');
    if (colon == std::string_view::npos) continue;
    const std::string name = lower(trim(line.substr(0, colon)));
    const std::string_view value = trim(line.substr(colon + 1));
    if (name == "content-type" && !haveType) {
      haveType = true;
      status.contentTypeFull = std::string(trim(value));
      status.contentType = lower(trim(value.substr(0, value.find(';'))));
    } else if (name == "content-length" && !haveLength) {
      haveLength = true;
      int64_t len = -1;
      const auto [q, qec] = std::from_chars(value.data(), value.data() + value.size(), len);
      if (qec != std::errc() || q != value.data() + value.size() || len < 0) {
        why = "bad content-length";
        return false;
      }
      status.contentLength = len;
    } else if (name == "transfer-encoding") {
      if (lower(value).find("chunked") != std::string::npos) chunked = true;
    }
  }
  return true;
}

// Parse a chunk-size line: hex size, optional ";chunk-ext" ignored after
// it. Rejects empty or non-hex sizes and sizes over the sanity cap.
bool parseChunkSize(const std::string& line, uint64_t& out) {
  std::string_view s = trim(line);
  const size_t semi = s.find(';');
  if (semi != std::string_view::npos) s = trim(s.substr(0, semi));
  if (s.empty()) return false;
  for (const char c : s) {
    if (!std::isxdigit(static_cast<unsigned char>(c))) return false;
  }
  uint64_t v = 0;
  const auto [p, ec] = std::from_chars(s.data(), s.data() + s.size(), v, 16);
  if (ec != std::errc() || p != s.data() + s.size()) return false;
  if (v > kMaxChunkSize) return false;
  out = v;
  return true;
}

}  // namespace

MediaFetcher::MediaFetcher(std::unique_ptr<Transport> t) : transport_(std::move(t)) {}

void MediaFetcher::cancel() {
  canceled_.store(true);
  if (transport_) transport_->cancel();
}

MediaFetcher::Result MediaFetcher::fetch(const std::string& url,
                                         const std::function<bool(const uint8_t*, size_t)>& onChunk) {
  return fetch(url, std::function<bool(const FetchStatus&)>{}, onChunk);
}

MediaFetcher::Result MediaFetcher::fetch(const std::string& url,
                                         const std::function<bool(const FetchStatus&)>& onHeaders,
                                         const std::function<bool(const uint8_t*, size_t)>& onChunk) {
  Result r;
  if (canceled_.load()) {
    r.error = "canceled";
    return r;
  }
  if (!transport_) {
    r.error = "no transport";
    return r;
  }
  ParsedUrl u;
  if (!parseHttpUrl(url, u)) {
    r.error = "unsupported url";
    return r;
  }

  // Every failure path below reports status.code == 0 (see the header).
  const auto fail = [&](const std::string& why) {
    r.ok = false;
    r.error = why;
    r.status.code = 0;
    return r;
  };
  // Cancel keeps any already-parsed status (unlike fail()).
  const auto canceledFail = [&]() {
    transport_->close();
    r.ok = false;
    r.error = "canceled";
    return r;
  };

  if (transport_->connect(u.host, u.port) < 0) {
    if (canceled_.load()) return canceledFail();
    return fail("connect failed");
  }

  const std::string hostHeader = u.port == 80 ? u.host : u.host + ":" + std::to_string(u.port);
  const std::string req = "GET " + u.path + " HTTP/1.1\r\nHost: " + hostHeader +
                          "\r\nUser-Agent: Radio305/0.1\r\nAccept: */*\r\nConnection: close\r\n\r\n";
  size_t sent = 0;
  while (sent < req.size()) {
    const int w = transport_->send(req.data() + sent, req.size() - sent);
    if (w <= 0) {
      if (canceled_.load()) return canceledFail();
      transport_->close();
      return fail("send failed");
    }
    sent += static_cast<size_t>(w);
  }

  // Read until the header terminator shows up; whatever arrived past it in
  // the same recv(s) is the start of the body and stays buffered.
  std::string buf;
  size_t headerLen = 0, bodyStart = 0;
  uint8_t scratch[kScratchSize];
  while (!findHeaderEnd(buf, headerLen, bodyStart)) {
    if (buf.size() > kMaxHeaderBytes) {
      transport_->close();
      return fail("headers too large");
    }
    const int n = transport_->recv(scratch, sizeof scratch);
    if (n < 0) {
      if (canceled_.load()) return canceledFail();
      transport_->close();
      return fail("recv failed");
    }
    if (n == 0) {
      if (canceled_.load()) return canceledFail();
      transport_->close();
      return fail("unexpected EOF");
    }
    buf.append(reinterpret_cast<const char*>(scratch), static_cast<size_t>(n));
  }
  if (headerLen > kMaxHeaderBytes) {
    transport_->close();
    return fail("headers too large");
  }

  bool chunked = false;
  std::string why;
  if (!parseHead(std::string_view(buf.data(), headerLen), r.status, chunked, why)) {
    transport_->close();
    return fail(why);
  }
  // Hand one piece of body to the callback. The piece counts as received
  // even when the callback then says stop: it was consumed. Returns false
  // only when the callback aborts (a missing callback just drains).
  const auto deliver = [&](const uint8_t* p, size_t n) {
    if (n == 0) return true;
    r.bytesReceived += static_cast<int64_t>(n);
    return !onChunk || onChunk(p, n);
  };

  // Headers are parsed: let the caller inspect (or cleanly abort) before
  // any body byte is delivered.
  if (onHeaders && !onHeaders(r.status)) {
    transport_->close();
    r.ok = true;  // clean abort, parsed status kept, 0 body bytes
    return r;
  }
  if (canceled_.load()) return canceledFail();

  if (chunked) {
    // Streamed chunked decoding (RFC 9112): chunk payload bytes go to
    // onChunk as they arrive, however recv() happens to slice them. A
    // small pending buffer holds only what one recv() returned and any
    // partial line, never a whole chunk.
    std::string pend = buf.substr(bodyStart);
    size_t pendPos = 0;
    enum class Rd { kOk, kEof, kCanceled, kError, kBad };
    const auto rdFail = [&](Rd rd) {
      if (rd == Rd::kCanceled) return canceledFail();
      transport_->close();
      if (rd == Rd::kEof) return fail("unexpected EOF");
      if (rd == Rd::kBad) return fail("bad chunked encoding");
      return fail("recv failed");
    };
    const auto fill = [&]() {
      if (pendPos < pend.size()) return Rd::kOk;
      pend.clear();
      pendPos = 0;
      if (canceled_.load()) return Rd::kCanceled;
      const int n = transport_->recv(scratch, sizeof scratch);
      if (n < 0) return canceled_.load() ? Rd::kCanceled : Rd::kError;
      if (n == 0) return canceled_.load() ? Rd::kCanceled : Rd::kEof;
      pend.append(reinterpret_cast<const char*>(scratch), static_cast<size_t>(n));
      return Rd::kOk;
    };
    // Read one LF-terminated line (CRLF also accepted, CR stripped). The
    // line is just the size line, a chunk terminator, or a trailer line.
    const auto readLine = [&](std::string& line) {
      line.clear();
      while (true) {
        if (canceled_.load()) return Rd::kCanceled;
        if (pendPos >= pend.size()) {
          const Rd fr = fill();
          if (fr != Rd::kOk) return fr;
        }
        const size_t nl = pend.find('\n', pendPos);
        if (nl == std::string::npos) {
          line.append(pend, pendPos, pend.size() - pendPos);
          pendPos = pend.size();
          if (line.size() > kMaxHeaderBytes) return Rd::kBad;
          continue;
        }
        line.append(pend, pendPos, nl - pendPos);
        pendPos = nl + 1;
        if (!line.empty() && line.back() == '\r') line.pop_back();
        return Rd::kOk;
      }
    };

    std::string line;
    while (true) {
      Rd rd = readLine(line);
      if (rd != Rd::kOk) return rdFail(rd);
      uint64_t chunkSize = 0;
      if (!parseChunkSize(line, chunkSize)) {
        transport_->close();
        return fail("bad chunked encoding");
      }
      if (chunkSize == 0) {
        // Optional trailers until a blank line.
        size_t trailerBytes = 0;
        while (true) {
          rd = readLine(line);
          if (rd != Rd::kOk) return rdFail(rd);
          if (line.empty()) break;
          trailerBytes += line.size() + 2;
          if (trailerBytes > kMaxHeaderBytes) {
            transport_->close();
            return fail("bad chunked encoding");
          }
        }
        transport_->close();
        r.ok = true;
        return r;
      }
      uint64_t remaining = chunkSize;
      while (remaining > 0) {
        if (canceled_.load()) return canceledFail();
        if (pendPos >= pend.size()) {
          rd = fill();
          if (rd != Rd::kOk) return rdFail(rd);
        }
        const size_t availNow = pend.size() - pendPos;
        const size_t take = static_cast<size_t>(std::min<uint64_t>(remaining, availNow));
        if (!deliver(reinterpret_cast<const uint8_t*>(pend.data() + pendPos), take)) {
          transport_->close();
          r.ok = true;  // clean abort from onChunk
          return r;
        }
        pendPos += take;
        remaining -= take;
        if (pendPos == pend.size()) {
          pend.clear();
          pendPos = 0;
        }
      }
      // Chunk data is followed by a CRLF (or bare LF) terminator line.
      rd = readLine(line);
      if (rd != Rd::kOk) return rdFail(rd);
      if (!line.empty()) {
        transport_->close();
        return fail("bad chunked encoding");
      }
    }
  }

  size_t avail = buf.size() - bodyStart;
  if (r.status.contentLength >= 0)
    avail = std::min(avail, static_cast<size_t>(r.status.contentLength));
  if (avail > 0 &&
      !deliver(reinterpret_cast<const uint8_t*>(buf.data() + bodyStart), avail)) {
    transport_->close();
    r.ok = true;  // clean abort
    return r;
  }

  while (r.status.contentLength < 0 || r.bytesReceived < r.status.contentLength) {
    if (canceled_.load()) return canceledFail();
    size_t want = sizeof scratch;
    if (r.status.contentLength >= 0)
      want = std::min(want, static_cast<size_t>(r.status.contentLength - r.bytesReceived));
    const int n = transport_->recv(scratch, want);
    if (n < 0) {
      if (canceled_.load()) return canceledFail();
      transport_->close();
      return fail("recv failed");
    }
    if (n == 0) {
      if (canceled_.load()) return canceledFail();
      transport_->close();
      if (r.status.contentLength >= 0 && r.bytesReceived < r.status.contentLength)
        return fail("unexpected EOF");
      r.ok = true;  // EOF terminates a length-less body
      return r;
    }
    if (!deliver(scratch, static_cast<size_t>(n))) {
      transport_->close();
      r.ok = true;  // clean abort
      return r;
    }
  }

  transport_->close();
  r.ok = true;
  return r;
}

// ---- Production POSIX transport (isolated: MediaFetcher needs none of this) ----
namespace {

class PosixTransport final : public Transport {
 public:
  ~PosixTransport() override { close(); }

  int connect(const std::string& host, int port) override {
    close();
    if (canceled_.load()) return -1;
    // Fast path: a literal IPv4 host needs no resolver (the PS5 has no
    // /etc/resolv.conf, and DLNA URLs are usually LAN IPs).
    in_addr addr4{};
    if (::inet_pton(AF_INET, host.c_str(), &addr4) == 1) {
      const int fd = ::socket(AF_INET, SOCK_STREAM, 0);
      if (fd < 0) return -1;
      fd_.store(fd);
      sockaddr_in a{};
      a.sin_family = AF_INET;
      a.sin_port = htons(static_cast<uint16_t>(port));
      a.sin_addr = addr4;
      if (!connectReady(fd, reinterpret_cast<sockaddr*>(&a), sizeof a)) {
        // Whoever wins the exchange owns the close (cancel() may have taken it).
        if (fd_.exchange(-1) == fd) ::close(fd);
        return -1;
      }
      return fd;
    }
#ifdef SR_PS5
    // The PS5 payload has no /etc/resolv.conf and getaddrinfo cannot be
    // canceled; refuse hostnames fast rather than stalling shutdown.
    return -1;
#else
    addrinfo hints{};
    hints.ai_family = AF_UNSPEC;
    hints.ai_socktype = SOCK_STREAM;
    addrinfo* res = nullptr;
    const std::string service = std::to_string(port);
    if (::getaddrinfo(host.c_str(), service.c_str(), &hints, &res) != 0) return -1;
    int fd = -1;
    for (addrinfo* ai = res; ai != nullptr; ai = ai->ai_next) {
      if (canceled_.load()) break;
      fd = ::socket(ai->ai_family, ai->ai_socktype, ai->ai_protocol);
      if (fd < 0) continue;
      fd_.store(fd);  // visible to cancel() while connecting
      if (connectReady(fd, ai->ai_addr, ai->ai_addrlen)) break;
      if (fd_.exchange(-1) == fd) ::close(fd);
      fd = -1;
    }
    ::freeaddrinfo(res);
    return fd;
#endif
  }

  int send(const void* data, size_t size) override {
    if (canceled_.load()) return -1;
    const int fd = fd_.load();
    if (fd < 0) return -1;
    const ssize_t n = ::send(fd, data, size, MSG_NOSIGNAL);
    if (canceled_.load()) return -1;
    return n < 0 ? -1 : static_cast<int>(n);
  }

  int recv(void* buf, size_t size) override {
    if (canceled_.load()) return -1;
    const int fd = fd_.load();
    if (fd < 0) return -1;
    const ssize_t n = ::recv(fd, buf, size, 0);
    if (canceled_.load()) return -1;
    return n < 0 ? -1 : static_cast<int>(n);
  }

  void close() override {
    const int fd = fd_.exchange(-1);
    if (fd >= 0) ::close(fd);
  }

  void cancel() override {
    canceled_.store(true);
    // Cancel takes ownership of the descriptor via the same exchange as close(),
    // so shutdown+close cannot race a concurrent close and a later-reused fd.
    const int fd = fd_.exchange(-1);
    if (fd >= 0) {
      ::shutdown(fd, SHUT_RDWR);
      ::close(fd);
    }
  }

 private:
  // Non-blocking connect bounded by polling in 100 ms slices up to
  // 5000 ms, checking canceled_ each slice (SO_SNDTIMEO alone does not
  // bound connect() on the PS5, where an unanswered SYN waits ~75 s).
  // On success the socket is blocking again with 10 s send/recv timeouts.
  bool connectReady(int fd, const sockaddr* addr, socklen_t len) {
    if (canceled_.load()) return false;
    const int fl = ::fcntl(fd, F_GETFL, 0);
    if (fl < 0) return false;
    if (::fcntl(fd, F_SETFL, fl | O_NONBLOCK) < 0) return false;
    bool ok = false;
    if (::connect(fd, addr, len) == 0) {
      ok = true;
    } else if (errno == EINPROGRESS) {
      int waitedMs = 0;
      while (!ok && waitedMs < 5000) {
        if (canceled_.load()) break;
        pollfd pf{};
        pf.fd = fd;
        pf.events = POLLOUT;
        const int pr = ::poll(&pf, 1, 100);
        if (pr > 0) {
          int err = 0;
          socklen_t elen = sizeof err;
          if (::getsockopt(fd, SOL_SOCKET, SO_ERROR, &err, &elen) == 0 && err == 0) ok = true;
          break;
        }
        if (pr < 0) {
          if (errno != EINTR) break;
          if (canceled_.load()) break;
        }
        waitedMs += 100;
      }
    }
    ::fcntl(fd, F_SETFL, fl);  // restore blocking mode
    if (!ok) return false;
    timeval tv{};
    tv.tv_sec = 10;
    ::setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);
    ::setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof tv);
    return true;
  }

  std::atomic<int> fd_{-1};
  std::atomic<bool> canceled_{false};
};

}  // namespace

std::unique_ptr<Transport> makePosixTransport() {
  return std::make_unique<PosixTransport>();
}

}  // namespace sr::dlna
