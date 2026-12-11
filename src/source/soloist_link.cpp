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
#include <cstring>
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

bool readFull(int fd, uint8_t* p, size_t n, const std::atomic<bool>& running) {
  while (n) {
    pollfd pf{fd, POLLIN, 0};
    const int pr = poll(&pf, 1, 500);
    if (!running) return false;
    if (pr == 0) continue;
    if (pr < 0) return false;
    const ssize_t r = recv(fd, p, n, 0);
    if (r <= 0) return false;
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
  host_ = wsHostPort.substr(0, c);
  if (c != std::string::npos) port_ = uint16_t(std::atoi(wsHostPort.c_str() + c + 1));
  thread_ = std::thread(&SoloistLink::run, this);
}

SoloistLink::~SoloistLink() {
  {
    std::lock_guard<std::mutex> l(covers_->mu);  // waits for a cover being handed over right now
    covers_->alive = false;
  }
  running_ = false;
  {
    std::lock_guard<std::mutex> lk(wsMx_);
    if (fd_ >= 0) shutdown(fd_, SHUT_RDWR);
  }
  if (thread_.joinable()) thread_.join();
}

void SoloistLink::command(const char* name) {
  std::lock_guard<std::mutex> lk(wsMx_);
  if (fd_ < 0) return;
  logf("soloist: command %s", name);
  wsSend(fd_, 1, std::string("{\"type\":\"command\",\"command\":\"") + name + "\"}");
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
  const std::string type = m.value("type", "");
  if (type == "track_changed") {  // this event's item can lack creators/parent: ask for the full state
    std::lock_guard<std::mutex> lk(wsMx_);
    if (fd_ >= 0) wsSend(fd_, 1, "{\"type\":\"command\",\"command\":\"get_state\"}");
  }
  if (type == "auth_state") {
    const bool in = m.value("logged_in", false);
    setLink(in ? SourceLink::Ready : SourceLink::SignedOut);
    if (in) {
      std::lock_guard<std::mutex> lk(wsMx_);
      if (fd_ >= 0) wsSend(fd_, 1, "{\"type\":\"command\",\"command\":\"get_state\"}");
    }
  }
  if (type == "error") logf("soloist: error %s", m.value("message", "").c_str());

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
    const std::string title = nameOf(item), uri = item.value("uri", "");
    std::string cover;
    if (deco.contains("visual_identity") && deco["visual_identity"].contains("cover") && deco["visual_identity"]["cover"].is_array()) {
      for (const auto& c : deco["visual_identity"]["cover"])
        if (c.value("size", "") == "default") cover = c.value("url", "");
      if (cover.empty() && !deco["visual_identity"]["cover"].empty()) cover = deco["visual_identity"]["cover"][0].value("url", "");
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
    const int fd = tcpConnect(ip.s_addr, port_, 3000);
    if (fd < 0) {
      if (lastFail != 1) logf("soloist: cannot connect to %s:%u (errno %d); retrying", host_.c_str(), port_, errno);
      lastFail = 1;
      down();
      std::this_thread::sleep_for(std::chrono::seconds(3));
      continue;
    }
    timeval tv{0, 0};
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);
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
    while (ok && resp.find("\r\n\r\n") == std::string::npos) {
      pollfd pf{fd, POLLIN, 0};
      if (std::chrono::steady_clock::now() > deadline) { ok = false; resp = "timeout: no reply in 5 s"; break; }
      if (poll(&pf, 1, 250) <= 0) continue;
      char c;
      if (recv(fd, &c, 1, 0) != 1) { ok = false; break; }
      resp += c;
      if (resp.size() > 8192) ok = false;
    }
    if (!ok || resp.find(" 101 ") == std::string::npos) {
      if (lastFail != 3) logf("soloist: WebSocket handshake failed (%s)", resp.substr(0, resp.find('\r')).c_str());
      lastFail = 3;
      close(fd);
      down();
      std::this_thread::sleep_for(std::chrono::seconds(3));
      continue;
    }
    {
      std::lock_guard<std::mutex> lk(wsMx_);
      fd_ = fd;
      wsSend(fd_, 1, "{\"type\":\"command\",\"command\":\"get_state\"}");
    }
    logf("soloist: connected to %s:%u", host_.c_str(), port_);
    lastFail = 0;
    setLink(SourceLink::Ready);  // (an auth_state saying otherwise follows)
    std::string msg;
    while (running_) {
      uint8_t h[2];
      if (!readFull(fd, h, 2, running_)) break;
      uint64_t n = h[1] & 0x7f;
      if (n == 126) {
        uint8_t e[2];
        if (!readFull(fd, e, 2, running_)) break;
        n = uint64_t(e[0]) << 8 | e[1];
      } else if (n == 127) {
        uint8_t e[8];
        if (!readFull(fd, e, 8, running_)) break;
        n = 0;
        for (int i = 0; i < 8; ++i) n = n << 8 | e[i];
      }
      uint8_t mk[4] = {0, 0, 0, 0};
      if ((h[1] & 0x80) && !readFull(fd, mk, 4, running_)) break;
      if (n > kMaxMessage) break;
      std::string data(size_t(n), '\0');
      if (n && !readFull(fd, reinterpret_cast<uint8_t*>(&data[0]), size_t(n), running_)) break;
      if (h[1] & 0x80)
        for (size_t i = 0; i < data.size(); ++i) data[i] = char(uint8_t(data[i]) ^ mk[i % 4]);
      const uint8_t op = h[0] & 0x0f;
      if (op == 8) break;
      if (op == 9) {
        std::lock_guard<std::mutex> lk(wsMx_);
        wsSend(fd, 10, data);
        continue;
      }
      if (op == 1 || op == 0) {
        if (msg.size() + data.size() > kMaxMessage) {
          logf("soloist: message over %zu bytes: reconnecting", kMaxMessage);
          break;
        }
        msg += data;
        if (h[0] & 0x80) {
          handle(msg);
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
    std::this_thread::sleep_for(std::chrono::seconds(2));
  }
}

}  // namespace sr
