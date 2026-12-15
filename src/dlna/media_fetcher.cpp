// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 ZackBeal
#include "dlna/media_fetcher.hpp"

#include <netdb.h>
#include <sys/socket.h>
#include <sys/types.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <cctype>
#include <charconv>
#include <cstdint>
#include <cstring>
#include <string_view>
#include <utility>

namespace sr::dlna {
namespace {

constexpr size_t kMaxHeaderBytes = 64 * 1024;
constexpr size_t kScratchSize = 4096;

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

}  // namespace

MediaFetcher::MediaFetcher(std::unique_ptr<Transport> t) : transport_(std::move(t)) {}

void MediaFetcher::cancel() {
  canceled_.store(true);
  if (transport_) transport_->cancel();
}

MediaFetcher::Result MediaFetcher::fetch(const std::string& url,
                                         const std::function<bool(const uint8_t*, size_t)>& onChunk) {
  canceled_.store(false);
  Result r;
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
  if (chunked) {
    transport_->close();
    return fail("chunked not supported");
  }

  // Hand one piece of body to the callback. The piece counts as received
  // even when the callback then says stop: it was consumed. Returns false
  // only when the callback aborts (a missing callback just drains).
  const auto deliver = [&](const uint8_t* p, size_t n) {
    if (n == 0) return true;
    r.bytesReceived += static_cast<int64_t>(n);
    return !onChunk || onChunk(p, n);
  };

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
    addrinfo hints{};
    hints.ai_family = AF_UNSPEC;
    hints.ai_socktype = SOCK_STREAM;
    addrinfo* res = nullptr;
    const std::string service = std::to_string(port);
    if (::getaddrinfo(host.c_str(), service.c_str(), &hints, &res) != 0) return -1;
    int fd = -1;
    for (addrinfo* ai = res; ai != nullptr; ai = ai->ai_next) {
      fd = ::socket(ai->ai_family, ai->ai_socktype, ai->ai_protocol);
      if (fd < 0) continue;
      if (::connect(fd, ai->ai_addr, ai->ai_addrlen) == 0) break;
      ::close(fd);
      fd = -1;
    }
    ::freeaddrinfo(res);
    fd_.store(fd);
    return fd_.load();
  }

  int send(const void* data, size_t size) override {
    const int fd = fd_.load();
    if (fd < 0) return -1;
    const ssize_t n = ::send(fd, data, size, MSG_NOSIGNAL);
    return n < 0 ? -1 : static_cast<int>(n);
  }

  int recv(void* buf, size_t size) override {
    const int fd = fd_.load();
    if (fd < 0) return -1;
    const ssize_t n = ::recv(fd, buf, size, 0);
    return n < 0 ? -1 : static_cast<int>(n);
  }

  void close() override {
    const int fd = fd_.exchange(-1);
    if (fd >= 0) ::close(fd);
  }

  void cancel() override {
    const int fd = fd_.load();
    if (fd >= 0) ::shutdown(fd, SHUT_RDWR);
  }

 private:
  std::atomic<int> fd_{-1};
};

}  // namespace

std::unique_ptr<Transport> makePosixTransport() {
  return std::make_unique<PosixTransport>();
}

}  // namespace sr::dlna
