// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 ZackBeal
#include "soloist_link.hpp"

#include <arpa/inet.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>
#include <chrono>
#include <cerrno>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <exception>
#include <mutex>
#include <random>
#include <string_view>
#include <system_error>

#include "../art/cover_art.hpp"
#include "../health_snapshot.hpp"
#include "../net/http.hpp"
#include "../platform/atomic_file.hpp"
#include "../platform/log.hpp"
#include "../platform/platform.hpp"
#include "../platform/redact.hpp"
#include "../third_party/nlohmann/json.hpp"

namespace sr {

namespace {

using json = nlohmann::json;
using net::dnsA;
using net::dnsAll;
using net::rnd32;
using net::sendAll;
using net::tcpConnect;

// ---- minimal WebSocket client (RFC 6455): text frames, ping/pong, close ----
constexpr int kConnectTimeoutMs = 1000;  // bound tcpConnect so a stop is prompt
constexpr int kBaseBackoffMs = 2000;     // first reconnect delay
constexpr int kMaxBackoffMs = 30000;     // backoff cap
constexpr int kPingEveryS = 15;          // WS keepalive ping interval (idle)
constexpr int kStallAfterS = 30;         // no inbound frame this long: dead link
constexpr int kSlxIdWaitS = 10;          // slx.id missing this long after an upgrade: reconnect (L5-15)
constexpr int kSlxIdPollMs = 250;        // how often the wait for slx.id re-reads it
constexpr size_t kSlxIdMaxBytes = 256;   // slx.id is a few short lines; bigger is refused
constexpr size_t kSlxCommMax = 32;       // longest accepted comm (kernel comm is 16)

int remainingMs(std::chrono::steady_clock::time_point deadline) {
  const auto now = std::chrono::steady_clock::now();
  if (now >= deadline) return 0;
  return int(std::chrono::duration_cast<std::chrono::milliseconds>(deadline - now).count());
}

bool wsSend(int fd, uint8_t op, const std::string& payload) {
  std::vector<uint8_t> f;
  f.push_back(uint8_t(0x80 | op));
  const size_t n = payload.size();
  if (n < 126) f.push_back(uint8_t(0x80 | n));
  else if (n < 65536) f.push_back(0x80 | 126), f.push_back(uint8_t(n >> 8)), f.push_back(uint8_t(n));
  else {
    f.push_back(0x80 | 127);
    for (int i = 7; i >= 0; --i) f.push_back(uint8_t(uint64_t(n) >> (8 * i)));
  }
  const uint32_t m = rnd32();
  const uint8_t mask[4] = {uint8_t(m), uint8_t(m >> 8), uint8_t(m >> 16), uint8_t(m >> 24)};
  f.insert(f.end(), mask, mask + 4);
  for (size_t i = 0; i < n; ++i) f.push_back(uint8_t(payload[i]) ^ mask[i % 4]);
  return sendAll(fd, f.data(), f.size());
}

ReadOutcome readFull(int fd, uint8_t* p, size_t n, const std::atomic<bool>& running,
                     std::chrono::steady_clock::time_point& lastIn,
                     std::chrono::steady_clock::time_point& lastPing, std::mutex& wsMx) {
  while (n) {
    if (!running) return ReadOutcome::StoppedByRequest;
    const auto now = std::chrono::steady_clock::now();
    if (now - lastIn >= std::chrono::seconds(kStallAfterS)) {
      logf("soloist: ws stall, reconnecting");
      return ReadOutcome::WsStallTimeout;
    }
    if (now - lastPing >= std::chrono::seconds(kPingEveryS)) {
      std::lock_guard<std::mutex> lk(wsMx);
      if (!wsSend(fd, 9, "")) {
        logf("soloist: wsSend failed (ping)");
        return ReadOutcome::IoError;
      }
      lastPing = now;
    }
    pollfd pf{fd, POLLIN, 0};
    const int pr = poll(&pf, 1, 500);
    if (!running) return ReadOutcome::StoppedByRequest;
    if (pr == 0) continue;
    if (pr < 0) return ReadOutcome::IoError;
    const ssize_t r = recv(fd, p, n, 0);
    if (r == 0) return ReadOutcome::PeerClosed;
    if (r < 0) return ReadOutcome::IoError;
    lastIn = std::chrono::steady_clock::now();
    p += r;
    n -= size_t(r);
  }
  return ReadOutcome::Ok;
}

std::string_view trimmed(std::string_view s) {
  while (!s.empty() && (s.front() == ' ' || s.front() == '\t' || s.front() == '\r')) s.remove_prefix(1);
  while (!s.empty() && (s.back() == ' ' || s.back() == '\t' || s.back() == '\r')) s.remove_suffix(1);
  return s;
}

// Whole-string decimal integer; false on empty, junk, trailing bytes or overflow.
bool parseInt(std::string_view v, long long& out) {
  if (v.empty() || v.size() > 20) return false;
  const std::string s(v);
  errno = 0;
  char* end = nullptr;
  const long long x = std::strtoll(s.c_str(), &end, 10);
  if (errno != 0 || end != s.c_str() + s.size()) return false;
  out = x;
  return true;
}

std::string nameOf(const json& e) {
  if (!e.is_object()) return "";
  auto d = e.find("decorations");
  if (d != e.end() && d->is_object()) {
    auto id = d->find("identity");
    if (id != d->end() && id->is_object() && id->contains("name") && (*id)["name"].is_string())
      return (*id)["name"].get<std::string>();
  }
  if (e.contains("name") && e["name"].is_string()) return e["name"].get<std::string>();
  return "";
}

// L5-12: one detached download, then whatever request queued meanwhile, under the same inflight
// gate. Shared state only (no `this`): the SoloistLink may be gone, and `alive` says so under the lock.
void coverWorker(std::shared_ptr<SoloistCovers> c) {
  std::string url;
  uint32_t gen = 0;
  {
    std::lock_guard<std::mutex> l(c->mu);
    if (!c->alive || !c->pending) {
      c->inflight = false;
      return;
    }
    url = std::move(c->pending->url);
    gen = c->pending->gen;
    c->pending.reset();
  }
  for (;;) {
    std::vector<uint8_t> bytes;
    if (c->fetch) {
      bytes = c->fetch(url);
    } else {
      net::HttpOptions o;
      o.caFile = c->ca;
      o.redirects = 2;
      bytes = net::httpGet(c->dns, url, o);
    }
    std::vector<uint8_t> rgba;
    std::string err;
    const bool ok = !bytes.empty() && decodeCover(bytes.data(), bytes.size(), rgba, err);

    std::lock_guard<std::mutex> l(c->mu);
    if (!c->alive) {
      c->inflight = false;
      return;
    }
    if (gen != c->gen) logf("soloist: cover for an earlier track arrived late; dropped");
    else if (bytes.empty()) {
      logf("soloist: cover download failed (%s)", sr::redactUrl(url).c_str());
      sr::healthSnapshot().noteWarn(sr::Component::Covers);
    } else if (!ok) {
      logf("soloist: cover: %s", err.c_str());
      sr::healthSnapshot().noteWarn(sr::Component::Covers);
    } else for (auto* m : c->meta) m->onCoverArt(rgba);

    if (!c->pending) {  // nothing queued: the gate closes
      c->inflight = false;
      return;
    }
    url = std::move(c->pending->url);
    gen = c->pending->gen;
    c->pending.reset();
  }
}

}  // namespace

SoloistLink::SoloistLink(std::string wsHostPort, std::string dnsServer, std::string caBundle,
                         std::vector<MetadataSink*> meta)
    : meta_(std::move(meta)) {
  covers_->dns = std::move(dnsServer);
  covers_->meta = meta_;
  if (!caBundle.empty() && access(caBundle.c_str(), R_OK) == 0) covers_->ca = std::move(caBundle);
  else logf("soloist: no CA bundle at %s: album art over plain HTTP", caBundle.c_str());
  const size_t c = wsHostPort.rfind(':');
  if (c == std::string::npos) {
    host_ = wsHostPort;
    logf("soloist: soloist_ws missing port, using default 9090");
  } else {
    host_ = wsHostPort.substr(0, c);
    const char* begin = wsHostPort.c_str() + c + 1;
    char* end = nullptr;
    const long p = std::strtol(begin, &end, 10);
    if (end == begin || *end != '\0' || p < 1 || p > 65535)
      logf("soloist: bad soloist_ws port '%s', using default 9090", begin);
    else
      port_ = uint16_t(p);
  }
  // L5-4: run() resolves host_ with inet_pton only (no DNS in the payload). Say so once here;
  // construction goes on, and the reconnect loop logs the follow-up errors.
  in_addr literal{};
  if (inet_pton(AF_INET, host_.c_str(), &literal) != 1)
    SR_LOG(sr::LogLevel::Warn,
           "soloist_ws: host '%s' must be an IPv4 literal (no DNS in payload); staying with 0.0.0.0",
           host_.c_str());
  thread_ = std::thread(&SoloistLink::run, this);
}

// Worst case for the join after `running_` is flipped: one bounded tcpConnect poll
// (kConnectTimeoutMs = 1 s) + one 500 ms readFull poll + a 250 ms handshake poll; the
// backoff waits wake at once on stopCv_. So run() returns well under 2 s, inside the
// 5 s ShutdownDeadline. No pthread_cancel/kill, no detach.
SoloistLink::~SoloistLink() {
  {
    std::lock_guard<std::mutex> l(covers_->mu);  // waits for a cover being handed over right now
    covers_->alive = false;
  }
  {
    std::lock_guard<std::mutex> lk(stopMu_);
    running_ = false;
  }
  stopCv_.notify_all();  // wakes a reconnect/backoff wait at once
  {
    std::lock_guard<std::mutex> lk(wsMx_);
    if (fd_ >= 0) shutdown(fd_, SHUT_RDWR);
  }
  if (thread_.joinable()) thread_.join();
}

void SoloistLink::waitStop(int ms) {
  std::unique_lock<std::mutex> lk(stopMu_);
  stopCv_.wait_for(lk, std::chrono::milliseconds(ms), [this] { return !running_.load(); });
}

void SoloistLink::command(const char* name) {
  std::lock_guard<std::mutex> lk(wsMx_);
  if (fd_ < 0) return;
  logf("soloist: command %s", name);
  if (!wsSend(fd_, 1, std::string("{\"type\":\"command\",\"command\":\"") + name + "\"}")) {
    logf("soloist: wsSend failed (command)");
    shutdown(fd_, SHUT_RDWR);  // let run() notice the dead link and reconnect
  }
}

// L5-12: at most one cover download runs at a time. A request that arrives meanwhile takes the
// pending slot (drop-oldest), and the running worker picks it up when its download ends, so a burst
// of skips costs one thread and one download. lastCover_ is run-thread only (handle() and here).
void SoloistLink::fetchCover(std::string url) {
  if (url.empty() || url == lastCover_) return;
  std::lock_guard<std::mutex> l(covers_->mu);
  if (!covers_->alive) return;
  if (covers_->dns.empty()) {
    if (lastCover_.empty()) logf("soloist: no dns= in config.txt: album art is off");
    lastCover_ = url;
    return;
  }
  lastCover_ = url;
  const uint32_t myGen = ++covers_->gen;
  covers_->pending = SoloistCovers::Pending{std::move(url), myGen};
  if (covers_->inflight) return;  // the running worker takes this request when its download ends
  covers_->inflight = true;
  try {
    if (covers_->failSpawn)  // test seam: fail as std::thread does when the system is out of threads
      throw std::system_error(std::make_error_code(std::errc::resource_unavailable_try_again), "test");
    std::thread(coverWorker, covers_).detach();
  } catch (const std::system_error&) {
    covers_->inflight = false;
    covers_->pending.reset();
    lastCover_.clear();  // so the next request for this URL spawns again
    SR_LOGT(sr::LogLevel::Warn, 60000, "soloist: cover thread spawn failed");
  }
}

void SoloistLink::setLink(SourceLink l) {
  if (l == link_) return;
  link_ = l;
  static const char* const kName[] = {"connecting", "offline", "signed out", "ready"};
  logf("soloist: link %s", kName[int(l)]);
  static const char* const kHealthName[] = {"connecting", "offline", "signed-out", "ready"};
  sr::healthSnapshot().noteSoloist(kHealthName[int(l)], consecutiveStalls_.load());
  for (auto* m : meta_) m->onLink(l);
}

void SoloistLink::handle(const std::string& text) {
  json m = json::parse(text, nullptr, false);
  if (m.is_discarded() || !m.is_object()) return;
  const std::string type = m.contains("type") && m["type"].is_string() ? m["type"].get<std::string>() : "";
  if (type == "track_changed") {  // this event's item can lack creators/parent: ask for the full state
    std::lock_guard<std::mutex> lk(wsMx_);
    if (fd_ >= 0 && !wsSend(fd_, 1, "{\"type\":\"command\",\"command\":\"get_state\"}")) {
      logf("soloist: wsSend failed (get_state)");
      shutdown(fd_, SHUT_RDWR);
    }
  }
  if (type == "auth_state") {
    const bool in = m.contains("logged_in") && m["logged_in"].is_boolean() && m["logged_in"].get<bool>();
    setLink(in ? SourceLink::Ready : SourceLink::SignedOut);
    if (in) {
      std::lock_guard<std::mutex> lk(wsMx_);
      if (fd_ >= 0 && !wsSend(fd_, 1, "{\"type\":\"command\",\"command\":\"get_state\"}")) {
        logf("soloist: wsSend failed (get_state)");
        shutdown(fd_, SHUT_RDWR);
      }
    }
  }
  if (type == "error") {
    // The server's text, URLs and tokens are never logged: only the fixed error class (L5-11).
    logf("soloist: error [%s]", sr::soloistErrName(sr::SoloistErr::Server));
  }

  const json& st = m.contains("state") && m["state"].is_object() ? m["state"] : m;
  if (st.contains("item") && st["item"].is_object()) {
    const json& item = st["item"];
    const json deco = item.contains("decorations") && item["decorations"].is_object() ? item["decorations"] : json::object();
    std::string artists;
    const json& cr = deco.contains("creators") ? deco["creators"] : (item.contains("creators") ? item["creators"] : json());
    if (cr.is_array())
      for (const auto& c : cr) {
        const std::string n = nameOf(c.contains("entity") ? c["entity"] : c);
        if (!n.empty()) artists += (artists.empty() ? "" : ", ") + n;
      }
    const json& par = deco.contains("parent") ? deco["parent"] : (item.contains("parent") ? item["parent"] : json());
    const std::string album = par.is_object() ? nameOf(par.contains("entity") ? par["entity"] : par) : "";
    const std::string title = nameOf(item),
                      uri = item.contains("uri") && item["uri"].is_string() ? item["uri"].get<std::string>() : "";
    std::string cover;
    if (deco.contains("visual_identity") && deco["visual_identity"].is_object() &&
        deco["visual_identity"].contains("cover") && deco["visual_identity"]["cover"].is_array()) {
      const json& covers = deco["visual_identity"]["cover"];
      for (const auto& c : covers) {
        if (c.is_object() && c.contains("size") && c["size"].is_string() &&
            c["size"].get<std::string>() == "default" && c.contains("url") && c["url"].is_string())
          cover = c["url"].get<std::string>();
      }
      if (cover.empty() && !covers.empty() && covers[0].is_object() && covers[0].contains("url") &&
          covers[0]["url"].is_string())
        cover = covers[0]["url"].get<std::string>();
    }
    const std::string key = uri + "\n" + title + "\n" + artists;
    if (!title.empty() && key != lastKey_) {
      lastKey_ = key;
      logf("soloist: now playing: %s - %s", sr::redactTitle(artists, 40).c_str(),
           sr::redactTitle(title, 40).c_str());
      NowPlaying np{title, artists, album, cover, uri, 0};
      for (auto* s : meta_) s->onNowPlaying(np);
    }
    if (!title.empty()) fetchCover(cover);  // also when a later get_state brings the cover
  }
  if (st.contains("status") && st["status"].is_string()) {
    const std::string s = st["status"].get<std::string>();
    if ((s == "playing" || s == "paused" || s == "idle") && s != lastStatus_) {
      logf("soloist: status %s", s.c_str());
      lastStatus_ = s;
      for (auto* sink : meta_) sink->onPlaybackState(s == "playing");
      if (s == "idle" && !lastKey_.empty()) {  // nothing loaded any more: no stale song on the wheel
        lastKey_.clear(), lastCover_.clear();  // (the next song brings its cover again)
        for (auto* sink : meta_) sink->onNowPlaying(NowPlaying{});
      }
    }
  }
}

// L5-15: slx.id is "pid=P", "comm=C", "start_sec=S", "start_usec=U" (any order; other keys ignored).
// Any problem (absent, oversized, unreadable, a missing or bad value) leaves slxId_ invalid.
void SoloistLink::readSlxId(const char* path) {
  slxId_ = SlxId{};  // invalid until a complete, well-formed file has been read
  // O_NOFOLLOW: a symlink in /data/soloist is never deliberate. S_ISREG below rejects
  // a device or directory inode substituted in its place.
  const int fd = ::open(path, O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
  if (fd < 0) return;  // absent, a symlink, or unreadable: treated the same
  struct stat st;
  if (::fstat(fd, &st) != 0 || !S_ISREG(st.st_mode)) {
    ::close(fd);
    return;
  }
  char buf[kSlxIdMaxBytes + 1];
  size_t n = 0;
  bool ioError = false;
  while (n <= kSlxIdMaxBytes) {  // one byte past the limit tells "oversized" from "exactly full"
    const ssize_t r = ::read(fd, buf + n, kSlxIdMaxBytes + 1 - n);
    if (r == 0) break;
    if (r < 0) {
      if (errno == EINTR) continue;
      ioError = true;
      break;
    }
    n += size_t(r);
  }
  ::close(fd);
  if (ioError || n > kSlxIdMaxBytes) return;

  SlxId id;
  bool hasPid = false, hasComm = false, hasSec = false, hasUsec = false;
  std::string_view rest(buf, n);
  while (!rest.empty()) {
    const size_t nl = rest.find('\n');
    const std::string_view line = rest.substr(0, nl);
    rest = nl == std::string_view::npos ? std::string_view() : rest.substr(nl + 1);
    const size_t eq = line.find('=');
    if (eq == std::string_view::npos) continue;  // not key=value: ignored like any extra line
    const std::string_view key = trimmed(line.substr(0, eq));
    const std::string_view val = trimmed(line.substr(eq + 1));
    long long x = 0;
    if (key == "pid") {
      if (!parseInt(val, x) || x <= 0 || x > 0x7fffffffLL) return;
      id.pid = int(x);
      hasPid = true;
    } else if (key == "comm") {
      if (val.empty() || val.size() > kSlxCommMax) return;
      for (const char ch : val)
        if (uint8_t(ch) < 0x20 || uint8_t(ch) == 0x7f) return;  // no control bytes in a comm
      id.comm = std::string(val);
      hasComm = true;
    } else if (key == "start_sec") {
      if (!parseInt(val, x) || x < 0) return;
      id.start_sec = x;
      hasSec = true;
    } else if (key == "start_usec") {
      if (!parseInt(val, x) || x < 0) return;
      id.start_usec = x;
      hasUsec = true;
    }
  }
  if (!(hasPid && hasComm && hasSec && hasUsec)) return;
  id.valid = true;
  slxId_ = id;
}

// Hang file for sr-launch (L5-2): the identity of the Soloist it watches, so it can tell a stale
// file from a live one. Refuses without a valid slx.id; never called from a test with the real path.
bool SoloistLink::publishHangFile(const char* path) {
  if (!slxId_.valid) {
    SR_LOGT(sr::LogLevel::Warn, 60000, "soloist: cannot publish hang file: slx.id invalid");
    return false;
  }
  char buf[256];
  const int n = std::snprintf(buf, sizeof buf,
                              "writer=radio305-core pid=%d\n"
                              "slx_pid=%d slx_comm=%s\n"
                              "slx_start_sec=%lld slx_start_usec=%lld\n"
                              "reason=ws-stall\n",
                              int(::getpid()), slxId_.pid, slxId_.comm.c_str(), slxId_.start_sec,
                              slxId_.start_usec);
  if (n < 0 || size_t(n) >= sizeof buf) {
    SR_LOG(sr::LogLevel::Warn, "soloist: hang file text too long; not published");
    return false;
  }
  std::string err;
  if (!sr::atomic_file::write(std::string(path), std::string(buf, size_t(n)), &err)) {
    SR_LOG(sr::LogLevel::Warn, "soloist: hang-file write failed: %s", err.c_str());
    return false;
  }
  return true;
}

// L5-2 escalation: the stall streak counts across reconnects (a complete frame resets it), so three
// silent connections in a row trigger it, provided Soloist has answered at least once in this run.
bool SoloistLink::shouldEscalate(unsigned stalls, bool hadAnyFrameEver, bool alreadyPublishedThisSession) {
  return stalls >= kEscalateStalls && hadAnyFrameEver && !alreadyPublishedThisSession;
}

// `hangPublishedThisSession_` is lifetime-scoped on purpose: once a hang file was published in this
// process, further publishes would overwrite evidence sr-launch is trying to consume. Reconnects
// do NOT clear it. Kept as a method so the intent is documented at both call sites.
void SoloistLink::startConnection() { /* lifetime-scoped: do not clear hangPublishedThisSession_ */ }

bool SoloistLink::recordDisconnect(ReadOutcome outcome) {
  if (outcome != ReadOutcome::WsStallTimeout) {
    consecutiveStalls_ = 0;
    return false;
  }
  const unsigned stalls = ++consecutiveStalls_;
  if (!shouldEscalate(stalls, hadAnyFrameEver_.load(), hangPublishedThisSession_)) return false;
  hangPublishedThisSession_ = true;  // set on the attempt, whatever the publish result
  SR_LOG(sr::LogLevel::Warn, "soloist: %u stalls in a row after Soloist had answered; publishing hang file",
         stalls);
  return true;
}

void SoloistLink::run() {
  int lastFail = 0;  // log each kind of failure once, until it changes
  link_ = SourceLink::Ready;
  setLink(SourceLink::Connecting);
  auto downSince = std::chrono::steady_clock::now();
  auto down = [&] {  // not connected: Connecting at first, Offline once it has lasted
    const double s = std::chrono::duration<double>(std::chrono::steady_clock::now() - downSince).count();
    if (s >= kOfflineAfterS) setLink(SourceLink::Offline);
  };
  while (running_) {
    in_addr ip{};
    inet_pton(AF_INET, host_.c_str(), &ip);
    // One deadline shared with tcpConnect: it polls at most this long, so a stop is prompt.
    const auto connectDeadline =
        std::chrono::steady_clock::now() + std::chrono::milliseconds(kConnectTimeoutMs);
    const int fd = tcpConnect(ip.s_addr, port_, remainingMs(connectDeadline));
    if (fd < 0) {
      if (lastFail != 1) logf("soloist: cannot connect to %s:%u (errno %d); retrying", host_.c_str(), port_, errno);
      lastFail = 1;
      down();
      waitStop(backoffMs_);
      backoffMs_ = std::min(backoffMs_ * 2, kMaxBackoffMs);
      continue;
    }
    uint8_t key[16];
    for (auto& b : key) b = uint8_t(rnd32());
    static const char* b64 = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    std::string k;
    for (int i = 0; i < 16; i += 3) {
      const uint32_t v = key[i] << 16 | (i + 1 < 16 ? key[i + 1] << 8 : 0) | (i + 2 < 16 ? key[i + 2] : 0);
      k += b64[(v >> 18) & 63], k += b64[(v >> 12) & 63];
      k += i + 1 < 16 ? b64[(v >> 6) & 63] : '=';
      k += i + 2 < 16 ? b64[v & 63] : '=';
    }
    const std::string hs = "GET / HTTP/1.1\r\nHost: " + host_ + ":" + std::to_string(port_) +
                           "\r\nUpgrade: websocket\r\nConnection: Upgrade\r\nSec-WebSocket-Key: " + k +
                           "\r\nSec-WebSocket-Version: 13\r\n\r\n";
    std::string resp;
    bool ok = sendAll(fd, hs.data(), hs.size());
    if (lastFail != 3) logf("soloist: tcp connected, handshake %s", ok ? "sent" : "send failed");
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    while (ok && running_ && resp.find("\r\n\r\n") == std::string::npos) {
      pollfd pf{fd, POLLIN, 0};
      if (std::chrono::steady_clock::now() > deadline) { ok = false; resp = "timeout: no reply in 5 s"; break; }
      if (poll(&pf, 1, 250) <= 0) continue;
      char c;
      if (recv(fd, &c, 1, 0) != 1) { ok = false; break; }
      resp += c;
      if (resp.size() > 8192) ok = false;
    }
    if (!running_) { close(fd); break; }
    if (!ok || resp.find(" 101 ") == std::string::npos) {
      if (lastFail != 3) logf("soloist: WebSocket handshake failed (%s)", resp.substr(0, resp.find('\r')).c_str());
      lastFail = 3;
      close(fd);
      down();
      waitStop(backoffMs_);
      backoffMs_ = std::min(backoffMs_ * 2, kMaxBackoffMs);
      continue;
    }
    bool sent = true;
    {
      std::lock_guard<std::mutex> lk(wsMx_);
      fd_ = fd;
      sent = wsSend(fd_, 1, "{\"type\":\"command\",\"command\":\"get_state\"}");
    }
    if (!sent) {
      logf("soloist: wsSend failed (get_state)");
      {
        std::lock_guard<std::mutex> lk(wsMx_);
        fd_ = -1;
      }
      close(fd);
      down();
      waitStop(backoffMs_);
      backoffMs_ = std::min(backoffMs_ * 2, kMaxBackoffMs);
      continue;
    }
    logf("soloist: connected to %s:%u", host_.c_str(), port_);
    lastFail = 0;
    backoffMs_ = kBaseBackoffMs;  // successful WS handshake: reset the reconnect backoff
    startConnection();  // L5-2: a new connection may publish the hang file again
    readSlxId();  // L5-15: Ready only once sr-launch has published the Soloist identity
    if (!slxId_.valid)
      SR_LOGT(sr::LogLevel::Warn, 60000, "soloist: slx.id not yet published; waiting for sr-launch");
    // While slx.id is missing the socket stays open (its frames wait in the kernel) and the file
    // is re-read every kSlxIdPollMs. After kSlxIdWaitS the loop below is skipped, and the
    // disconnect path at the bottom reconnects (readSlxId runs again on that upgrade).
    const auto gateStart = std::chrono::steady_clock::now();
    while (running_ && !slxId_.valid &&
           std::chrono::steady_clock::now() - gateStart < std::chrono::seconds(kSlxIdWaitS)) {
      waitStop(kSlxIdPollMs);
      readSlxId();
    }
    // Metadata flows regardless of slx.id: publishHangFile() fails closed on invalid slx.id, so the
    // worst case without the identity file is losing the hang-publish escalation, not the WS stream.
    setLink(SourceLink::Ready);  // (an auth_state saying otherwise follows)
    if (!slxId_.valid && running_)
      logf("soloist: slx.id still missing after %d s; continuing without hang supervision", kSlxIdWaitS);
    auto lastIn = std::chrono::steady_clock::now();
    auto lastPing = lastIn;
    std::string msg;
    ReadOutcome outcome = ReadOutcome::Ok;  // why the last WebSocket read stopped (L5-2)
    auto rd = [&](uint8_t* p, size_t n) {
      outcome = readFull(fd, p, n, running_, lastIn, lastPing, wsMx_);
      return outcome == ReadOutcome::Ok;
    };
    while (running_) {
      uint8_t h[2];
      if (!rd(h, 2)) break;
      uint64_t n = h[1] & 0x7f;
      if (n == 126) {
        uint8_t e[2];
        if (!rd(e, 2)) break;
        n = uint64_t(e[0]) << 8 | e[1];
      } else if (n == 127) {
        uint8_t e[8];
        if (!rd(e, 8)) break;
        n = 0;
        for (int i = 0; i < 8; ++i) n = n << 8 | e[i];
      }
      uint8_t mk[4] = {0, 0, 0, 0};
      if ((h[1] & 0x80) && !rd(mk, 4)) break;
      if (n > kMaxMessage) break;
      std::string data(size_t(n), '\0');
      if (n && !rd(reinterpret_cast<uint8_t*>(&data[0]), size_t(n))) break;
      if (h[1] & 0x80)
        for (size_t i = 0; i < data.size(); ++i) data[i] = char(uint8_t(data[i]) ^ mk[i % 4]);
      // One complete frame: Soloist has answered (L5-2, never reset), and the stall streak restarts.
      hadAnyFrameEver_.store(true, std::memory_order_relaxed);
      consecutiveStalls_ = 0;
      const uint8_t op = h[0] & 0x0f;
      if (op == 8) break;
      if (op == 9) {
        std::lock_guard<std::mutex> lk(wsMx_);
        if (!wsSend(fd, 10, data)) {
          logf("soloist: wsSend failed (pong)");
          break;
        }
        continue;
      }
      if (op == 1 || op == 0) {
        if (msg.size() + data.size() > kMaxMessage) {
          logf("soloist: message over %zu bytes: reconnecting", kMaxMessage);
          break;
        }
        msg += data;
        if (h[0] & 0x80) {
          try {
            handle(msg);
          } catch (const std::exception& e) {
            logf("soloist: event handling failed (%s)", e.what());
          }
          msg.clear();
        }
      }
    }
    {
      std::lock_guard<std::mutex> lk(wsMx_);
      fd_ = -1;
    }
    close(fd);
    logf("soloist: disconnected; retrying");
    lastStatus_.clear();  // its status is asked for again on the next connection
    if (running_) setLink(SourceLink::Connecting);
    if (recordDisconnect(outcome)) publishHangFile();  // L5-2: only a silent socket counts
    downSince = std::chrono::steady_clock::now();
    waitStop(backoffMs_);
    backoffMs_ = std::min(backoffMs_ * 2, kMaxBackoffMs);
  }
}

}  // namespace sr
