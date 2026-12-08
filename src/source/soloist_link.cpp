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
#include "../platform/platform.hpp"
#include "../third_party/nlohmann/json.hpp"

namespace sr {

namespace {

using json = nlohmann::json;

uint32_t rnd32() {
  static std::mt19937 g{std::random_device{}()};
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
  fcntl(fd, F_SETFL, fl | O_NONBLOCK);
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
      close(fd);
      errno = err;
      return -1;
    }
  }
  fcntl(fd, F_SETFL, fl);
  int one = 1;
  setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof one);
  return fd;
}

bool sendAll(int fd, const void* p, size_t n) {
  const auto* c = static_cast<const uint8_t*>(p);
  while (n) {
    const ssize_t w = send(fd, c, n, MSG_NOSIGNAL);
    if (w <= 0) return false;
    c += w;
    n -= size_t(w);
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
    const ssize_t rl = recv(fd, r, sizeof r, 0);
    if (rl < 12 || r[0] != q[0] || r[1] != q[1] || (r[3] & 0xf)) continue;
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

// Plain HTTP GET; returns the body (empty on failure). Follows nothing.
std::vector<uint8_t> httpGet(const std::string& dns, const std::string& url) {
  std::string u = url;
  if (u.rfind("https://", 0) == 0) u = "http://" + u.substr(8);
  if (u.rfind("http://", 0) != 0) return {};
  const size_t hs = 7, slash = u.find('/', hs);
  const std::string host = u.substr(hs, slash == std::string::npos ? std::string::npos : slash - hs);
  const std::string path = slash == std::string::npos ? "/" : u.substr(slash);
  // Try every address the name resolves to (an edge that ignores port 80 shouldn't
  // cost the cover), with a short connect timeout, two rounds at most.
  std::vector<uint8_t> resp;
  std::string why;
  for (int round = 0; round < 2 && resp.empty(); ++round) {
    const auto ips = dnsAll(dns, host);
    if (ips.empty()) {
      why = "cannot resolve " + host;
      continue;
    }
    for (size_t i = 0; i < ips.size() && i < 4 && resp.empty(); ++i) {
      char ipt[INET_ADDRSTRLEN] = {};
      inet_ntop(AF_INET, &ips[i], ipt, sizeof ipt);
      const int fd = tcpConnect(ips[i], 80, 4000);
      if (fd < 0) {
        why = std::string("connect ") + ipt + " errno " + std::to_string(errno);
        continue;
      }
      const std::string req = "GET " + path + " HTTP/1.0\r\nHost: " + host + "\r\nUser-Agent: spotify-radio\r\nConnection: close\r\n\r\n";
      std::vector<uint8_t> got;
      if (sendAll(fd, req.data(), req.size())) {
        uint8_t buf[16384];
        ssize_t r;
        while ((r = recv(fd, buf, sizeof buf, 0)) > 0 && got.size() < (8u << 20)) got.insert(got.end(), buf, buf + r);
      }
      close(fd);
      if (got.size() >= 12 && !std::memcmp(got.data() + 9, "200", 3)) resp.swap(got);
      else why = std::string(ipt) + (got.size() >= 12 ? " answered " + std::string(got.begin() + 9, got.begin() + 12) : " sent no reply");
    }
  }
  if (resp.empty()) {
    logf("soloist: %s", why.c_str());
    return {};
  }
  static const uint8_t sep[] = {'\r', '\n', '\r', '\n'};
  auto it = std::search(resp.begin(), resp.end(), sep, sep + 4);
  if (it == resp.end()) return {};
  return std::vector<uint8_t>(it + 4, resp.end());
}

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

SoloistLink::SoloistLink(std::string wsHostPort, std::string dnsServer, std::vector<MetadataSink*> meta)
    : dns_(std::move(dnsServer)), meta_(std::move(meta)) {
  const size_t c = wsHostPort.rfind(':');
  host_ = wsHostPort.substr(0, c);
  if (c != std::string::npos) port_ = uint16_t(std::atoi(wsHostPort.c_str() + c + 1));
  thread_ = std::thread(&SoloistLink::run, this);
}

SoloistLink::~SoloistLink() {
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
  const uint32_t gen = ++coverGen_;
  std::thread([this, url, gen] {
    const auto bytes = httpGet(dns_, url);
    std::vector<uint8_t> rgba;
    std::string err;
    if (gen != coverGen_) {
      logf("soloist: cover for an earlier track arrived late; dropped");
    } else if (bytes.empty()) {
      logf("soloist: cover download failed (%s)", url.c_str());
    } else if (decodeCover(bytes.data(), bytes.size(), rgba, err)) {
      if (gen == coverGen_) for (auto* m : meta_) m->onCoverArt(rgba);
    } else {
      logf("soloist: cover: %s", err.c_str());
    }
  }).detach();
}

void SoloistLink::handle(const std::string& text) {
  json m = json::parse(text, nullptr, false);
  if (m.is_discarded() || !m.is_object()) return;
  const std::string type = m.value("type", "");
  if (type == "track_changed") {  // this event's item can lack creators/parent: ask for the full state
    std::lock_guard<std::mutex> lk(wsMx_);
    if (fd_ >= 0) wsSend(fd_, 1, "{\"type\":\"command\",\"command\":\"get_state\"}");
  }
  if (type == "auth_state" && m.value("logged_in", false)) {
    std::lock_guard<std::mutex> lk(wsMx_);
    if (fd_ >= 0) wsSend(fd_, 1, "{\"type\":\"command\",\"command\":\"get_state\"}");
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
      lastStatus_ = s;
      for (auto* sink : meta_) sink->onPlaybackState(s == "playing");
    }
  }
}

void SoloistLink::run() {
  int lastFail = 0;  // log each kind of failure once, until it changes
  while (running_) {
    in_addr ip{};
    inet_pton(AF_INET, host_.c_str(), &ip);
    const int fd = tcpConnect(ip.s_addr, port_, 3000);
    if (fd < 0) {
      if (lastFail != 1) logf("soloist: cannot connect to %s:%u (errno %d); retrying", host_.c_str(), port_, errno);
      lastFail = 1;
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
      if (n > (16u << 20)) break;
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
    std::this_thread::sleep_for(std::chrono::seconds(2));
  }
}

}  // namespace sr
