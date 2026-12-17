// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 ZackBeal
#include "soloist_link.hpp"

#include <arpa/inet.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>

#include <algorithm>
#include <chrono>
#include <cerrno>
#include <condition_variable>
#include <cstdlib>
#include <cstring>
#include <exception>
#include <mutex>
#include <random>

#include "../art/cover_art.hpp"
#include "../net/http.hpp"
#include "../platform/platform.hpp"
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

bool readFull(int fd, uint8_t* p, size_t n, const std::atomic<bool>& running,
              std::chrono::steady_clock::time_point& lastIn,
              std::chrono::steady_clock::time_point& lastPing, std::mutex& wsMx) {
  while (n) {
    if (!running) return false;
    const auto now = std::chrono::steady_clock::now();
    if (now - lastIn >= std::chrono::seconds(kStallAfterS)) {
      logf("soloist: ws stall, reconnecting");
      return false;
    }
    if (now - lastPing >= std::chrono::seconds(kPingEveryS)) {
      std::lock_guard<std::mutex> lk(wsMx);
      if (!wsSend(fd, 9, "")) {
        logf("soloist: wsSend failed (ping)");
        return false;
      }
      lastPing = now;
    }
    pollfd pf{fd, POLLIN, 0};
    const int pr = poll(&pf, 1, 500);
    if (!running) return false;
    if (pr == 0) continue;
    if (pr < 0) return false;
    const ssize_t r = recv(fd, p, n, 0);
    if (r <= 0) return false;
    lastIn = std::chrono::steady_clock::now();
    p += r;
    n -= size_t(r);
  }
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

}  // namespace

SoloistLink::SoloistLink(std::string wsHostPort, std::string dnsServer, std::string caBundle,
                         std::vector<MetadataSink*> meta)
    : dns_(std::move(dnsServer)), meta_(std::move(meta)) {
  covers_->meta = meta_;
  if (!caBundle.empty() && access(caBundle.c_str(), R_OK) == 0) ca_ = std::move(caBundle);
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

void SoloistLink::fetchCover(std::string url) {
  if (url.empty() || url == lastCover_) return;
  if (dns_.empty()) {
    if (lastCover_.empty()) logf("soloist: no dns= in config.txt: album art is off");
    lastCover_ = url;
    return;
  }
  lastCover_ = url;
  uint32_t gen;
  {
    std::lock_guard<std::mutex> l(covers_->mu);
    gen = ++covers_->gen;
  }
  std::thread([c = covers_, dns = dns_, ca = ca_, url, gen] {  // owns copies: safe after we're gone
    net::HttpOptions o;
    o.caFile = ca, o.redirects = 2;
    const auto bytes = net::httpGet(dns, url, o);
    std::vector<uint8_t> rgba;
    std::string err;
    const bool ok = !bytes.empty() && decodeCover(bytes.data(), bytes.size(), rgba, err);
    std::lock_guard<std::mutex> l(c->mu);
    if (!c->alive) return;
    if (gen != c->gen) logf("soloist: cover for an earlier track arrived late; dropped");
    else if (bytes.empty()) logf("soloist: cover download failed (%s)", url.c_str());
    else if (!ok) logf("soloist: cover: %s", err.c_str());
    else for (auto* m : c->meta) m->onCoverArt(rgba);
  }).detach();
}

void SoloistLink::setLink(SourceLink l) {
  if (l == link_) return;
  link_ = l;
  static const char* const kName[] = {"connecting", "offline", "signed out", "ready"};
  logf("soloist: link %s", kName[int(l)]);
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
    const std::string em = m.contains("message") && m["message"].is_string() ? m["message"].get<std::string>() : "";
    logf("soloist: error %s", em.c_str());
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
      logf("soloist: now playing: %s - %s", artists.c_str(), title.c_str());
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
    setLink(SourceLink::Ready);  // (an auth_state saying otherwise follows)
    auto lastIn = std::chrono::steady_clock::now();
    auto lastPing = lastIn;
    std::string msg;
    while (running_) {
      uint8_t h[2];
      if (!readFull(fd, h, 2, running_, lastIn, lastPing, wsMx_)) break;
      uint64_t n = h[1] & 0x7f;
      if (n == 126) {
        uint8_t e[2];
        if (!readFull(fd, e, 2, running_, lastIn, lastPing, wsMx_)) break;
        n = uint64_t(e[0]) << 8 | e[1];
      } else if (n == 127) {
        uint8_t e[8];
        if (!readFull(fd, e, 8, running_, lastIn, lastPing, wsMx_)) break;
        n = 0;
        for (int i = 0; i < 8; ++i) n = n << 8 | e[i];
      }
      uint8_t mk[4] = {0, 0, 0, 0};
      if ((h[1] & 0x80) && !readFull(fd, mk, 4, running_, lastIn, lastPing, wsMx_)) break;
      if (n > kMaxMessage) break;
      std::string data(size_t(n), '\0');
      if (n && !readFull(fd, reinterpret_cast<uint8_t*>(&data[0]), size_t(n), running_, lastIn, lastPing, wsMx_)) break;
      if (h[1] & 0x80)
        for (size_t i = 0; i < data.size(); ++i) data[i] = char(uint8_t(data[i]) ^ mk[i % 4]);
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
    downSince = std::chrono::steady_clock::now();
    waitStop(backoffMs_);
    backoffMs_ = std::min(backoffMs_ * 2, kMaxBackoffMs);
  }
}

}  // namespace sr
