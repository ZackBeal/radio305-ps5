// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 ZackBeal
// DlnaSource end-to-end (loopback): description, SetAVTransportURI + Play
// over WAV and chunked L16, active gating, pause/resume/stop, fast stop().
#include <arpa/inet.h>
#include <netinet/in.h>
#include <poll.h>
#include <signal.h>
#include <sys/socket.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

#include "art/cover_art.hpp"
#include "dlna/avtransport.hpp"
#include "dlna/soap.hpp"
#include "source/dlna_source.hpp"

using namespace std::chrono_literals;
using sr::DlnaState;
using sr::DlnaStatus;

static int g_fail = 0;
#define CHECK(c)                                                                               \
  do {                                                                                         \
    if (!(c)) {                                                                                \
      std::fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #c);                        \
      ++g_fail;                                                                                \
    }                                                                                          \
  } while (0)

static bool has(const std::string& s, const std::string& needle) {
  return s.find(needle) != std::string::npos;
}

template <typename Pred>
static bool waitFor(Pred pred, int timeoutMs = 5000) {
  const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeoutMs);
  while (std::chrono::steady_clock::now() < deadline) {
    if (pred()) return true;
    std::this_thread::sleep_for(10ms);
  }
  return pred();
}

static std::string xmlEscape(const std::string& s) {
  std::string out;
  for (const char c : s) {
    switch (c) {
      case '&': out += "&amp;"; break;
      case '<': out += "&lt;"; break;
      case '>': out += "&gt;"; break;
      case '"': out += "&quot;"; break;
      case '\'': out += "&apos;"; break;
      default: out += c; break;
    }
  }
  return out;
}

static bool sendAllFd(int fd, const std::string& data) {
  size_t sent = 0;
  while (sent < data.size()) {
    const ssize_t n = ::send(fd, data.data() + sent, data.size() - sent, MSG_NOSIGNAL);
    if (n <= 0) return false;
    sent += static_cast<size_t>(n);
  }
  return true;
}

static void appendU16Le(std::vector<uint8_t>& out, uint16_t v) {
  out.push_back(static_cast<uint8_t>(v & 0xFF));
  out.push_back(static_cast<uint8_t>((v >> 8) & 0xFF));
}
static void appendU32Le(std::vector<uint8_t>& out, uint32_t v) {
  for (int i = 0; i < 4; ++i) out.push_back(static_cast<uint8_t>((v >> (8 * i)) & 0xFF));
}
static void appendU32Be(std::vector<uint8_t>& out, uint32_t v) {
  for (int i = 3; i >= 0; --i) out.push_back(static_cast<uint8_t>((v >> (8 * i)) & 0xFF));
}
static void appendStr(std::vector<uint8_t>& out, const char* s) {
  while (*s != '\0') out.push_back(static_cast<uint8_t>(*s++));
}

static int16_t toneSample(size_t i, double rate, double freq, int amp) {
  return static_cast<int16_t>(amp * std::sin(2.0 * 3.141592653589793 * freq * double(i) / rate));
}

static std::vector<uint8_t> makeWav() {
  const uint32_t rate = 44100;
  const size_t frames = rate * 15 / 100;  // 0.15 s
  std::vector<uint8_t> data;
  for (size_t i = 0; i < frames; ++i) {
    const int16_t v = toneSample(i, rate, 440.0, 12000);
    appendU16Le(data, static_cast<uint16_t>(v));
    appendU16Le(data, static_cast<uint16_t>(v));
  }
  std::vector<uint8_t> fmt;
  appendU16Le(fmt, 1);
  appendU16Le(fmt, 2);
  appendU32Le(fmt, rate);
  appendU32Le(fmt, rate * 4);
  appendU16Le(fmt, 4);
  appendU16Le(fmt, 16);
  std::vector<uint8_t> out;
  appendStr(out, "RIFF");
  appendU32Le(out, static_cast<uint32_t>(4 + 8 + fmt.size() + 8 + data.size()));
  appendStr(out, "WAVE");
  appendStr(out, "fmt ");
  appendU32Le(out, static_cast<uint32_t>(fmt.size()));
  out.insert(out.end(), fmt.begin(), fmt.end());
  appendStr(out, "data");
  appendU32Le(out, static_cast<uint32_t>(data.size()));
  out.insert(out.end(), data.begin(), data.end());
  return out;
}

static std::vector<uint8_t> makeL16Be(size_t frames) {
  std::vector<uint8_t> out;
  out.reserve(frames * 4);
  for (size_t i = 0; i < frames; ++i) {
    const uint16_t v = static_cast<uint16_t>(toneSample(i, 48000.0, 440.0, 8000));
    out.push_back(static_cast<uint8_t>((v >> 8) & 0xFF));
    out.push_back(static_cast<uint8_t>(v & 0xFF));
    out.push_back(static_cast<uint8_t>((v >> 8) & 0xFF));
    out.push_back(static_cast<uint8_t>(v & 0xFF));
  }
  return out;
}

static uint32_t pngCrc(const uint8_t* p, size_t n) {
  uint32_t crc = 0xFFFFFFFFu;
  for (size_t i = 0; i < n; ++i) {
    crc ^= p[i];
    for (int k = 0; k < 8; ++k) crc = (crc >> 1) ^ (0xEDB88320u & (0u - (crc & 1u)));
  }
  return crc ^ 0xFFFFFFFFu;
}

static void pngChunk(std::vector<uint8_t>& out, const char* name, const std::vector<uint8_t>& data) {
  appendU32Be(out, static_cast<uint32_t>(data.size()));
  const size_t crcStart = out.size();
  appendStr(out, name);
  out.insert(out.end(), data.begin(), data.end());
  appendU32Be(out, pngCrc(out.data() + crcStart, 4 + data.size()));
}

// Smallest useful PNG: 2x2 RGB, stored (uncompressed) zlib blocks.
static std::vector<uint8_t> makeTinyPng() {
  std::vector<uint8_t> ihdr;
  appendU32Be(ihdr, 2);
  appendU32Be(ihdr, 2);
  ihdr.push_back(8);  // bit depth
  ihdr.push_back(2);  // color type RGB
  ihdr.push_back(0);
  ihdr.push_back(0);
  ihdr.push_back(0);
  const uint8_t raw[] = {0, 255, 0, 0, 0, 255, 0, 0, 0, 0, 255, 255, 255, 0};
  uint32_t a = 1, b = 0;
  for (const uint8_t c : raw) {
    a = (a + c) % 65521;
    b = (b + a) % 65521;
  }
  std::vector<uint8_t> idat;
  idat.push_back(0x78);
  idat.push_back(0x01);
  idat.push_back(0x01);  // final stored block
  const uint16_t len = static_cast<uint16_t>(sizeof raw);
  idat.push_back(static_cast<uint8_t>(len & 0xFF));
  idat.push_back(static_cast<uint8_t>((len >> 8) & 0xFF));
  const uint16_t nlen = static_cast<uint16_t>(~len);
  idat.push_back(static_cast<uint8_t>(nlen & 0xFF));
  idat.push_back(static_cast<uint8_t>((nlen >> 8) & 0xFF));
  idat.insert(idat.end(), raw, raw + sizeof raw);
  appendU32Be(idat, (b << 16) | a);
  std::vector<uint8_t> out = {137, 80, 78, 71, 13, 10, 26, 10};
  pngChunk(out, "IHDR", ihdr);
  pngChunk(out, "IDAT", idat);
  pngChunk(out, "IEND", {});
  return out;
}

struct MediaServer {
  std::atomic<bool> stop{false};
  int listenFd = -1;
  int port = 0;
  std::thread th;
  std::vector<uint8_t> wav;
  std::vector<uint8_t> l16;
  std::vector<uint8_t> longL16;
  std::vector<uint8_t> png;
  std::atomic<int> longRequests{0};

  void start() {
    wav = makeWav();
    l16 = makeL16Be(48000 / 2);          // 0.5 s
    longL16 = makeL16Be(48000 * 4);      // 4 s
    png = makeTinyPng();
    listenFd = ::socket(AF_INET, SOCK_STREAM, 0);
    const int one = 1;
    ::setsockopt(listenFd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
    sockaddr_in a{};
    a.sin_family = AF_INET;
    a.sin_port = 0;
    ::inet_pton(AF_INET, "127.0.0.1", &a.sin_addr);
    ::bind(listenFd, reinterpret_cast<sockaddr*>(&a), sizeof a);
    ::listen(listenFd, 16);
    sockaddr_in got{};
    socklen_t gl = sizeof got;
    ::getsockname(listenFd, reinterpret_cast<sockaddr*>(&got), &gl);
    port = ::ntohs(got.sin_port);
    th = std::thread([this]() { loop(); });
  }

  void shutdown() {
    stop.store(true);
    if (th.joinable()) th.join();
    if (listenFd >= 0) ::close(listenFd);
  }

  void loop() {
    while (!stop.load()) {
      pollfd pfd{};
      pfd.fd = listenFd;
      pfd.events = POLLIN;
      if (::poll(&pfd, 1, 200) <= 0) continue;
      const int c = ::accept(listenFd, nullptr, nullptr);
      if (c >= 0) {
        handle(c);
        ::close(c);
      }
    }
  }

  void handle(int c) {
    std::string req;
    char buf[4096];
    while (req.find("\r\n\r\n") == std::string::npos && req.size() < 16384) {
      const ssize_t n = ::recv(c, buf, sizeof buf, 0);
      if (n <= 0) return;
      req.append(buf, static_cast<size_t>(n));
    }
    std::string path = "/";
    const size_t sp1 = req.find(' ');
    const size_t sp2 = sp1 == std::string::npos ? sp1 : req.find(' ', sp1 + 1);
    if (sp1 != std::string::npos && sp2 != std::string::npos)
      path = req.substr(sp1 + 1, sp2 - sp1 - 1);
    const size_t q = path.find('?');
    if (q != std::string::npos) path.erase(q);

    if (path == "/track.wav") {
      sendAllFd(c, "HTTP/1.1 200 OK\r\nContent-Type: audio/wav\r\nContent-Length: " +
                       std::to_string(wav.size()) + "\r\nConnection: close\r\n\r\n");
      sendAllFd(c, std::string(reinterpret_cast<const char*>(wav.data()), wav.size()));
    } else if (path == "/track.l16" || path == "/long.l16") {
      if (path == "/long.l16") longRequests.fetch_add(1);
      const std::vector<uint8_t>& body = path == "/track.l16" ? l16 : longL16;
      sendAllFd(c, "HTTP/1.1 200 OK\r\nContent-Type: audio/L16;rate=48000;channels=2\r\n"
                   "Transfer-Encoding: chunked\r\nConnection: close\r\n\r\n");
      size_t off = 0;
      while (off < body.size()) {
        const size_t n = std::min<size_t>(16384, body.size() - off);
        char hdr[32];
        std::snprintf(hdr, sizeof hdr, "%zx\r\n", n);
        if (!sendAllFd(c, hdr)) return;
        if (!sendAllFd(c, std::string(reinterpret_cast<const char*>(body.data() + off), n)))
          return;
        if (!sendAllFd(c, "\r\n")) return;
        off += n;
      }
      sendAllFd(c, "0\r\n\r\n");
    } else if (path == "/cover.png") {
      sendAllFd(c, "HTTP/1.1 200 OK\r\nContent-Type: image/png\r\nContent-Length: " +
                       std::to_string(png.size()) + "\r\nConnection: close\r\n\r\n");
      sendAllFd(c, std::string(reinterpret_cast<const char*>(png.data()), png.size()));
    } else {
      sendAllFd(c, "HTTP/1.1 404 Not Found\r\nContent-Length: 4\r\nConnection: close\r\n\r\nnope");
    }
  }
};

static bool readAll(int fd, std::string& out) {
  char buf[8192];
  for (;;) {
    const ssize_t n = ::recv(fd, buf, sizeof buf, 0);
    if (n < 0) {
      if (errno == EINTR) continue;
      return false;
    }
    if (n == 0) return true;
    out.append(buf, static_cast<size_t>(n));
  }
}

static int connectLoopback(int port) {
  const int fd = ::socket(AF_INET, SOCK_STREAM, 0);
  if (fd < 0) return -1;
  timeval tv{};
  tv.tv_sec = 3;
  ::setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);
  ::setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof tv);
  sockaddr_in a{};
  a.sin_family = AF_INET;
  a.sin_port = ::htons(static_cast<uint16_t>(port));
  ::inet_pton(AF_INET, "127.0.0.1", &a.sin_addr);
  if (::connect(fd, reinterpret_cast<sockaddr*>(&a), sizeof a) != 0) {
    ::close(fd);
    return -1;
  }
  return fd;
}

static std::string httpGet(int port, const std::string& path) {
  const int fd = connectLoopback(port);
  if (fd < 0) return {};
  sendAllFd(fd, "GET " + path + " HTTP/1.1\r\nHost: 127.0.0.1\r\nConnection: close\r\n\r\n");
  std::string out;
  readAll(fd, out);
  ::close(fd);
  return out;
}

// Send one raw HTTP request (verbatim) and read the whole response.
static std::string rawHttp(int port, const std::string& request) {
  const int fd = connectLoopback(port);
  if (fd < 0) return {};
  sendAllFd(fd, request);
  std::string out;
  readAll(fd, out);
  ::close(fd);
  return out;
}

static std::string soap(int port, const std::string& action, const std::string& inner,
                        const std::string& target = "/AVTransport/control") {
  const std::string service = "urn:schemas-upnp-org:service:AVTransport:1";
  const std::string body =
      "<?xml version=\"1.0\" encoding=\"utf-8\"?>"
      "<s:Envelope xmlns:s=\"http://schemas.xmlsoap.org/soap/envelope/\" "
      "s:encodingStyle=\"http://schemas.xmlsoap.org/soap/encoding/\">"
      "<s:Body><u:" +
      action + " xmlns:u=\"" + service + "\">" + inner + "</u:" + action +
      "></s:Body></s:Envelope>";
  const int fd = connectLoopback(port);
  if (fd < 0) return {};
  const std::string req = "POST " + target +
                          " HTTP/1.1\r\nHost: 127.0.0.1\r\n"
                          "Content-Type: text/xml; charset=\"utf-8\"\r\nSOAPAction: \"" +
                          service + "#" + action + "\"\r\nContent-Length: " +
                          std::to_string(body.size()) + "\r\nConnection: close\r\n\r\n" + body;
  sendAllFd(fd, req);
  std::string out;
  readAll(fd, out);
  ::close(fd);
  return out;
}

static std::string didl(const std::string& title, const std::string& artist,
                        const std::string& album, const std::string& artUri,
                        const std::string& protocolInfo) {
  return "<DIDL-Lite xmlns=\"urn:schemas-upnp-org:device-1-0\" "
         "xmlns:dc=\"http://purl.org/dc/elements/1.1/\" "
         "xmlns:upnp=\"urn:schemas-upnp-org:device-1-0\">"
         "<item id=\"1\" parentID=\"0\" restricted=\"1\">"
         "<res protocolInfo=\"" +
         xmlEscape(protocolInfo) + "\">http://127.0.0.1/</res>" +
         (artUri.empty() ? std::string()
                         : "<upnp:albumArtURI>" + xmlEscape(artUri) + "</upnp:albumArtURI>") +
         (album.empty() ? std::string() : "<upnp:album>" + xmlEscape(album) + "</upnp:album>") +
         (artist.empty() ? std::string()
                         : "<upnp:artist>" + xmlEscape(artist) + "</upnp:artist>") +
         "<dc:title>" + xmlEscape(title) + "</dc:title>"
                           "</item></DIDL-Lite>";
}

static std::string setUri(int port, const std::string& uri, const std::string& metadata) {
  return soap(port, "SetAVTransportURI",
              "<InstanceID>0</InstanceID><CurrentURI>" + xmlEscape(uri) +
                  "</CurrentURI><CurrentURIMetaData>" + xmlEscape(metadata) +
                  "</CurrentURIMetaData>");
}

struct Consumer {
  explicit Consumer(sr::PcmPipeline& p) : pipe(p) {}
  sr::PcmPipeline& pipe;
  std::atomic<bool> stop{false};
  std::atomic<bool> holdPull{false};
  std::atomic<uint64_t> frames{0};
  std::atomic<uint64_t> voiced{0};
  std::thread th;

  void start() {
    th = std::thread([this]() {
      std::vector<int16_t> buf(1024 * 2);
      while (!stop.load()) {
        if (holdPull.load()) {
          std::this_thread::sleep_for(2ms);
          continue;
        }
        const size_t n = pipe.pullAvailable(buf.data(), 1024);
        if (n == 0) {
          std::this_thread::sleep_for(2ms);
          continue;
        }
        frames.fetch_add(n);
        uint64_t v = 0;
        for (size_t i = 0; i < n; ++i)
          if (buf[i * 2] != 0 || buf[i * 2 + 1] != 0) ++v;
        voiced.fetch_add(v);
      }
    });
  }
  void shutdown() {
    stop.store(true);
    if (th.joinable()) th.join();
  }
};

// Holds the consumer for the guard's lifetime; holdPull is reset on every exit
// path (including early returns), and release() lets a test drain mid-scope.
struct PullHold {
  explicit PullHold(Consumer& c) : c_(c) { c_.holdPull.store(true); }
  ~PullHold() { c_.holdPull.store(false); }
  void release() { c_.holdPull.store(false); }
  PullHold(const PullHold&) = delete;
  PullHold& operator=(const PullHold&) = delete;

 private:
  Consumer& c_;
};

int main() {
  ::signal(SIGPIPE, SIG_IGN);

  // Transport state table: idempotent Play/Pause/Stop dedupe (no duplicate
  // callbacks), Pause from STOPPED faults 701, Pause->Play fires onPlay again,
  // and SetAVTransportURI resets to STOPPED.
  {
    struct CountingListener : sr::dlna::avtransport::Listener {
      int setUriCalls = 0;
      int playCalls = 0;
      int pauseCalls = 0;
      int stopCalls = 0;
      void onSetUri(std::string_view, std::string_view) override { ++setUriCalls; }
      void onPlay() override { ++playCalls; }
      void onPause() override { ++pauseCalls; }
      void onStop() override { ++stopCalls; }
    };
    using sr::dlna::avtransport::Transport;
    using sr::dlna::avtransport::TransportState;
    CountingListener l;
    Transport t(sr::dlna::avtransport::Config{}, &l);
    const auto makeReq = [](const char* action) {
      sr::dlna::soap::Request r;
      r.id.serviceType = "urn:schemas-upnp-org:service:AVTransport:1";
      r.id.action = action;
      return r;
    };
    auto setUriReq = makeReq("SetAVTransportURI");
    setUriReq.args.emplace_back("CurrentURI", "http://127.0.0.1/unit.wav");
    setUriReq.args.emplace_back("CurrentURIMetaData", "m");
    CHECK(!t.handle(setUriReq).fault);
    CHECK(t.currentUri() == "http://127.0.0.1/unit.wav");
    CHECK(l.setUriCalls == 1);

    CHECK(!t.handle(makeReq("Play")).fault);
    CHECK(t.state() == TransportState::Playing);
    CHECK(l.playCalls == 1);
    CHECK(!t.handle(makeReq("Play")).fault);  // dedupe: no second onPlay
    CHECK(t.state() == TransportState::Playing);
    CHECK(l.playCalls == 1);

    CHECK(!t.handle(makeReq("Pause")).fault);
    CHECK(t.state() == TransportState::Paused);
    CHECK(l.pauseCalls == 1);
    CHECK(!t.handle(makeReq("Pause")).fault);  // dedupe
    CHECK(l.pauseCalls == 1);

    CHECK(!t.handle(makeReq("Play")).fault);  // Pause->Play fires onPlay again
    CHECK(t.state() == TransportState::Playing);
    CHECK(l.playCalls == 2);

    CHECK(!t.handle(makeReq("Stop")).fault);
    CHECK(t.state() == TransportState::Stopped);
    CHECK(l.stopCalls == 1);
    CHECK(!t.handle(makeReq("Stop")).fault);  // Stop from STOPPED: silent no-op
    CHECK(t.state() == TransportState::Stopped);
    CHECK(l.stopCalls == 1);

    const auto pauseStopped = t.handle(makeReq("Pause"));
    CHECK(pauseStopped.fault);
    CHECK(has(pauseStopped.envelope, "<errorCode>701</errorCode>"));
    CHECK(has(pauseStopped.envelope, "Transition not available"));
    CHECK(t.state() == TransportState::Stopped);
    CHECK(l.pauseCalls == 1);

    t.setState(TransportState::NoMediaPresent);
    const char* const noMediaActions[] = {"Play", "Pause", "Stop"};
    for (const char* act : noMediaActions) {
      const auto r = t.handle(makeReq(act));
      CHECK(r.fault);
      CHECK(has(r.envelope, "<errorCode>701</errorCode>"));
      CHECK(has(r.envelope, "Transition not available"));
    }
    CHECK(l.playCalls == 2);
    CHECK(l.pauseCalls == 1);
    CHECK(l.stopCalls == 1);

    t.setState(TransportState::Stopped);
    CHECK(!t.handle(makeReq("Play")).fault);
    CHECK(t.state() == TransportState::Playing);
    CHECK(l.playCalls == 3);
    setUriReq.args[0].second = "http://127.0.0.1/unit2.wav";
    CHECK(!t.handle(setUriReq).fault);
    CHECK(t.state() == TransportState::Stopped);
    CHECK(t.currentUri() == "http://127.0.0.1/unit2.wav");
    CHECK(l.setUriCalls == 2);
  }

  MediaServer server;
  server.start();
  CHECK(server.port > 0);
  const std::string base = "http://127.0.0.1:" + std::to_string(server.port);

  sr::PcmPipeline pipe(48000, {48000, 2});
  std::mutex statusMu;
  std::vector<DlnaStatus> statuses;
  std::mutex coverMu;
  std::vector<size_t> coverSizes;
  std::vector<uint8_t> lastCover;

  sr::DlnaConfig cfg;
  cfg.friendlyName = "Test Radio";
  cfg.bindAddress = "127.0.0.1";
  cfg.httpPort = 0;
  cfg.enableSsdp = false;
  sr::DlnaSource src(cfg, pipe,
                     [&](const DlnaStatus& st) {
                       std::lock_guard<std::mutex> lk(statusMu);
                       statuses.push_back(st);
                     },
                     [&](const std::vector<uint8_t>& rgba) {
                       std::lock_guard<std::mutex> lk(coverMu);
                       coverSizes.push_back(rgba.size());
                        lastCover = rgba;
                     });
  CHECK(src.start());
  CHECK(src.boundPort() > 0);
  CHECK(src.advertiseIp() == "127.0.0.1");
  CHECK(src.cover().empty());
  const int port = src.boundPort();

  Consumer consumer(pipe);
  consumer.start();
  src.setActive(true);

  const auto transportState = [&]() {
    const std::string r = soap(port, "GetTransportInfo", "<InstanceID>0</InstanceID>");
    if (has(r, "<CurrentTransportState>STOPPED</CurrentTransportState>")) return std::string("STOPPED");
    if (has(r, "<CurrentTransportState>PLAYING</CurrentTransportState>")) return std::string("PLAYING");
    if (has(r, "<CurrentTransportState>PAUSED_PLAYBACK</CurrentTransportState>"))
      return std::string("PAUSED_PLAYBACK");
    return std::string();
  };

  // Test 1: device description.
  {
    const std::string desc = httpGet(port, "/desc.xml");
    CHECK(has(desc, "HTTP/1.1 200 OK"));
    CHECK(has(desc, "<friendlyName>Test Radio</friendlyName>"));
    CHECK(has(desc, "MediaRenderer"));
    CHECK(has(desc, "<UDN>uuid:"));
  }

  // Test 2: WAV SetURI + Play, decoded PCM, cover, EOF -> STOPPED.
  {
    const uint64_t voiced0 = consumer.voiced.load();
    const std::string meta = didl("Test Title", "Test Artist", "Test Album",
                                  base + "/cover.png", "http-get:*:audio/wav:*");
    CHECK(has(setUri(port, base + "/track.wav", meta), "HTTP/1.1 200 OK"));
    CHECK(has(soap(port, "Play", "<InstanceID>0</InstanceID>"), "HTTP/1.1 200 OK"));
    CHECK(waitFor([&]() { return consumer.voiced.load() > voiced0; }));
    CHECK(waitFor([&]() {
      std::lock_guard<std::mutex> lk(statusMu);
      for (const auto& st : statuses)
        if (st.state == DlnaState::Playing && st.title == "Test Title" &&
            st.artist == "Test Artist" && st.album == "Test Album")
          return true;
      return false;
    }));
    CHECK(waitFor([&]() {
      std::lock_guard<std::mutex> lk(coverMu);
      for (const size_t s : coverSizes)
        if (s == sr::kIconBytes) return true;
      return false;
    }, 3000));
    {
      std::vector<uint8_t> seen;
      {
        std::lock_guard<std::mutex> lk(coverMu);
        seen = lastCover;
      }
      CHECK(seen.size() == sr::kIconBytes);
      CHECK(src.cover() == seen);  // cover() replays the fetched art
    }
    CHECK(waitFor([&]() { return transportState() == "STOPPED"; }));
    CHECK(waitFor([&]() { return src.status().state == DlnaState::Idle; }));
  }

  // Test 3: active gating on chunked L16 - nothing flows while inactive.
  {
    src.setActive(false);
    const std::string meta =
        didl("L16 Track", "Gated Artist", "", "", "http-get:*:audio/L16;rate=48000;channels=2:*");
    CHECK(has(setUri(port, base + "/track.l16", meta), "HTTP/1.1 200 OK"));
    CHECK(waitFor([&]() { return src.cover().empty(); }));  // no-art URI clears the cache
    CHECK(has(soap(port, "Play", "<InstanceID>0</InstanceID>"), "HTTP/1.1 200 OK"));
    const uint64_t frames0 = consumer.frames.load();
    std::this_thread::sleep_for(400ms);
    CHECK(consumer.frames.load() == frames0);
    src.setActive(true);
    CHECK(waitFor([&]() { return consumer.frames.load() > frames0 + 1000; }));
    CHECK(waitFor([&]() { return transportState() == "STOPPED"; }));
  }

  // Test 3b: Play->Play dedupes at the transport (onPlay once, fetch worker
  // not restarted); Pause from STOPPED faults 701 and leaves state STOPPED;
  // Pause->Play resumes and fires onPlay again.
  {
    const std::string meta =
        didl("Dedupe Track", "Dedupe Artist", "", "",
             "http-get:*:audio/L16;rate=48000;channels=2:*");
    CHECK(has(setUri(port, base + "/long.l16", meta), "HTTP/1.1 200 OK"));

    const std::string pauseResp = soap(port, "Pause", "<InstanceID>0</InstanceID>");
    CHECK(has(pauseResp, "<errorCode>701</errorCode>"));
    CHECK(has(pauseResp, "Transition not available"));
    CHECK(transportState() == "STOPPED");
    CHECK(src.status().state == DlnaState::Idle);

    auto playingStatuses = [&]() {
      std::lock_guard<std::mutex> lk(statusMu);
      int n = 0;
      for (const auto& st : statuses)
        if (st.state == DlnaState::Playing && st.title == "Dedupe Track") ++n;
      return n;
    };
    // Hold the consumer so the 4 s track cannot drain to EOF before the
    // Pause/Play actions; the fetch worker stays alive for the whole check.
    consumer.holdPull.store(true);
    const int long0 = server.longRequests.load();
    CHECK(has(soap(port, "Play", "<InstanceID>0</InstanceID>"), "HTTP/1.1 200 OK"));
    CHECK(has(soap(port, "Play", "<InstanceID>0</InstanceID>"), "HTTP/1.1 200 OK"));
    CHECK(transportState() == "PLAYING");
    CHECK(waitFor([&]() { return playingStatuses() == 1; }));
    CHECK(waitFor([&]() { return server.longRequests.load() == long0 + 1; }));
    std::this_thread::sleep_for(150ms);
    CHECK(playingStatuses() == 1);
    CHECK(server.longRequests.load() == long0 + 1);

    CHECK(has(soap(port, "Pause", "<InstanceID>0</InstanceID>"), "HTTP/1.1 200 OK"));
    CHECK(waitFor([&]() { return transportState() == "PAUSED_PLAYBACK"; }));
    CHECK(has(soap(port, "Play", "<InstanceID>0</InstanceID>"), "HTTP/1.1 200 OK"));
    CHECK(waitFor([&]() { return transportState() == "PLAYING"; }));
    CHECK(waitFor([&]() { return playingStatuses() == 2; }));
    std::this_thread::sleep_for(100ms);
    CHECK(server.longRequests.load() == long0 + 1);

    CHECK(has(soap(port, "Stop", "<InstanceID>0</InstanceID>"), "HTTP/1.1 200 OK"));
    CHECK(waitFor([&]() { return transportState() == "STOPPED"; }));
    CHECK(waitFor([&]() { return src.status().state == DlnaState::Idle; }));
    consumer.holdPull.store(false);
    pipe.requestFlush();
    CHECK(waitFor([&]() { return pipe.bufferedFrames() == 0; }));
  }

  // Test 3c: after natural EOF, Play restarts playback (transport must sync
  // STOPPED on the Play request itself, not stay PLAYING and dedupe it).
  {
    const std::string meta =
        didl("Restart Track", "Restart Artist", "", "",
             "http-get:*:audio/L16;rate=48000;channels=2:*");
    CHECK(has(setUri(port, base + "/long.l16", meta), "HTTP/1.1 200 OK"));
    auto playingStatuses = [&]() {
      std::lock_guard<std::mutex> lk(statusMu);
      int n = 0;
      for (const auto& st : statuses)
        if (st.state == DlnaState::Playing && st.title == "Restart Track") ++n;
      return n;
    };
    consumer.holdPull.store(true);
    const int long0 = server.longRequests.load();
    CHECK(has(soap(port, "Play", "<InstanceID>0</InstanceID>"), "HTTP/1.1 200 OK"));
    CHECK(waitFor([&]() { return playingStatuses() == 1; }));
    CHECK(waitFor([&]() { return server.longRequests.load() == long0 + 1; }));
    consumer.holdPull.store(false);
    CHECK(waitFor([&]() { return src.status().state == DlnaState::Idle; }));

    // Deliberately no GetTransportInfo here: the Play request must observe EOF.
    CHECK(has(soap(port, "Play", "<InstanceID>0</InstanceID>"), "HTTP/1.1 200 OK"));
    CHECK(waitFor([&]() { return playingStatuses() == 2; }));
    CHECK(transportState() == "PLAYING");
    CHECK(waitFor([&]() { return server.longRequests.load() == long0 + 2; }));

    CHECK(has(soap(port, "Stop", "<InstanceID>0</InstanceID>"), "HTTP/1.1 200 OK"));
    CHECK(waitFor([&]() { return src.status().state == DlnaState::Idle; }));
    CHECK(waitFor([&]() { return transportState() == "STOPPED"; }));
  }

  // Test 3d: same EOF restart via a query-string'd control URL (path must be
  // normalized like renderer.cpp's pathOf before the gate compares it).
  {
    const std::string qpath = "/AVTransport/control?instance=0";
    const std::string meta =
        didl("Query Path Track", "Query Artist", "", "",
             "http-get:*:audio/L16;rate=48000;channels=2:*");
    CHECK(has(setUri(port, base + "/long.l16", meta), "HTTP/1.1 200 OK"));
    auto playingStatuses = [&]() {
      std::lock_guard<std::mutex> lk(statusMu);
      int n = 0;
      for (const auto& st : statuses)
        if (st.state == DlnaState::Playing && st.title == "Query Path Track") ++n;
      return n;
    };
    consumer.holdPull.store(true);
    const int long0 = server.longRequests.load();
    CHECK(has(soap(port, "Play", "<InstanceID>0</InstanceID>", qpath), "HTTP/1.1 200 OK"));
    CHECK(waitFor([&]() { return playingStatuses() == 1; }));
    CHECK(waitFor([&]() { return server.longRequests.load() == long0 + 1; }));
    consumer.holdPull.store(false);
    CHECK(waitFor([&]() { return src.status().state == DlnaState::Idle; }));

    // No GetTransportInfo before this Play: the query-string'd Play itself
    // must observe EOF and restart the fetch worker.
    CHECK(has(soap(port, "Play", "<InstanceID>0</InstanceID>", qpath), "HTTP/1.1 200 OK"));
    CHECK(waitFor([&]() { return playingStatuses() == 2; }));
    CHECK(transportState() == "PLAYING");
    CHECK(waitFor([&]() { return server.longRequests.load() == long0 + 2; }));

    CHECK(has(soap(port, "Stop", "<InstanceID>0</InstanceID>"), "HTTP/1.1 200 OK"));
    CHECK(waitFor([&]() { return src.status().state == DlnaState::Idle; }));
    CHECK(waitFor([&]() { return transportState() == "STOPPED"; }));
  }

  // Test 4: pause holds the stream, resume flows, stop idles; fast stop().
  {
    const std::string meta =
        didl("Long Track", "Long Artist", "Long Album", "",
             "http-get:*:audio/L16;rate=48000;channels=2:*");
    CHECK(has(setUri(port, base + "/long.l16", meta), "HTTP/1.1 200 OK"));
    // Hold the consumer while Play fills the ring. The fetcher blocks on a full
    // ring (750 ms = 36000 frames) long before long.l16 (4 s) can reach EOF, so
    // Pause always lands while the source is still Playing.
    PullHold hold(consumer);
    CHECK(has(soap(port, "Play", "<InstanceID>0</InstanceID>"), "HTTP/1.1 200 OK"));
    CHECK(waitFor([&]() {
      return src.status().state == DlnaState::Playing && pipe.bufferedFrames() >= 5000;
    }));

    CHECK(has(soap(port, "Pause", "<InstanceID>0</InstanceID>"), "HTTP/1.1 200 OK"));
    CHECK(waitFor([&]() { return src.status().state == DlnaState::Paused; }));
    // Release the consumer: the buffered audio drains (poll up to 2 s, not a
    // fixed window), and then the paused source must produce nothing.
    hold.release();
    CHECK(waitFor([&]() { return pipe.bufferedFrames() == 0; }, 2000));
    // The consumer counts frames after its pull returns: let that settle.
    std::this_thread::sleep_for(20ms);
    const uint64_t held1 = consumer.frames.load();
    std::this_thread::sleep_for(250ms);
    CHECK(consumer.frames.load() == held1);

    CHECK(has(soap(port, "Play", "<InstanceID>0</InstanceID>"), "HTTP/1.1 200 OK"));
    CHECK(waitFor([&]() { return consumer.frames.load() > held1 + 2000; }));

    // If long.l16 reaches EOF before Stop, the server marks transport STOPPED and Stop is a 200 no-op; the worker has already gone Idle and the ring drains.
    CHECK(has(soap(port, "Stop", "<InstanceID>0</InstanceID>"), "HTTP/1.1 200 OK"));
    CHECK(waitFor([&]() { return src.status().state == DlnaState::Idle; }));
    CHECK(waitFor([&]() { return pipe.bufferedFrames() == 0; }, 2000));
    std::this_thread::sleep_for(20ms);
    const uint64_t stopped1 = consumer.frames.load();
    std::this_thread::sleep_for(200ms);
    CHECK(consumer.frames.load() == stopped1);
  }

  // Test 5: cover() snapshot repopulates after a no-art URI cleared it.
  {
    const std::string meta =
        didl("Cover Again", "", "", base + "/cover.png", "http-get:*:audio/wav:*");
    CHECK(has(setUri(port, base + "/track.wav", meta), "HTTP/1.1 200 OK"));
    CHECK(waitFor([&]() { return src.cover().size() == sr::kIconBytes; }, 3000));
    std::vector<uint8_t> seen;
    {
      std::lock_guard<std::mutex> lk(coverMu);
      seen = lastCover;
    }
    CHECK(seen.size() == sr::kIconBytes);
    CHECK(src.cover() == seen);
    const std::string noArt =
        didl("No Cover", "", "", "", "http-get:*:audio/wav:*");
    CHECK(has(setUri(port, base + "/track.wav", noArt), "HTTP/1.1 200 OK"));
    CHECK(waitFor([&]() { return src.cover().empty(); }));
  }

  // Test 5b: setCallbacks() atomically replays the current status + cover to
  // the newly attached callbacks (synchronously, exactly once each), and live
  // callbacks then go to the new recipients.
  {
    const std::string meta =
        didl("Replay Track", "Replay Artist", "", base + "/cover.png",
             "http-get:*:audio/L16;rate=48000;channels=2:*");
    CHECK(has(setUri(port, base + "/long.l16", meta), "HTTP/1.1 200 OK"));
    // Hold the consumer through Play -> Pause so EOF cannot race the Pause.
    PullHold hold(consumer);
    CHECK(has(soap(port, "Play", "<InstanceID>0</InstanceID>"), "HTTP/1.1 200 OK"));
    CHECK(waitFor([&]() { return src.cover().size() == sr::kIconBytes; }, 3000));
    CHECK(has(soap(port, "Pause", "<InstanceID>0</InstanceID>"), "HTTP/1.1 200 OK"));
    CHECK(waitFor([&]() { return src.status().state == DlnaState::Paused; }));
    hold.release();

    std::mutex replayMu;
    std::vector<DlnaStatus> replayStatuses;
    std::vector<uint8_t> replayCover;
    int replayCoverCalls = 0;
    src.setCallbacks(
        [&](const DlnaStatus& st) {
          std::lock_guard<std::mutex> lk(replayMu);
          replayStatuses.push_back(st);
        },
        [&](const std::vector<uint8_t>& rgba) {
          std::lock_guard<std::mutex> lk(replayMu);
          replayCover = rgba;
          ++replayCoverCalls;
        });
    // Replay is synchronous: both must already have arrived, with no wait.
    std::vector<uint8_t> replayedCover;
    {
      std::lock_guard<std::mutex> lk(replayMu);
      CHECK(replayStatuses.size() == 1);
      if (replayStatuses.size() == 1) {
        CHECK(replayStatuses[0].state == DlnaState::Paused);
        CHECK(replayStatuses[0].title == "Replay Track");
        CHECK(replayStatuses[0].artist == "Replay Artist");
      }
      CHECK(replayCoverCalls == 1);
      replayedCover = replayCover;
    }
    CHECK(replayedCover == src.cover());
    CHECK(waitFor([&]() {
      std::lock_guard<std::mutex> lk(replayMu);
      return replayCover.size() == sr::kIconBytes;
    }));
    // Live delivery now reaches the new callbacks too.
    CHECK(has(soap(port, "Stop", "<InstanceID>0</InstanceID>"), "HTTP/1.1 200 OK"));
    CHECK(waitFor([&]() {
      std::lock_guard<std::mutex> lk(replayMu);
      for (const auto& st : replayStatuses)
        if (st.state == DlnaState::Idle) return true;
      return false;
    }));
  }

  // Test 6: malformed Content-Length values get a 400; spaces/tabs around a
  // valid value are accepted.
  {
    const char* badValues[] = {"-1",         "+5",      "",        "12x",
                               "1 2",        "200000",  "999999999999999999999999999999"};
    for (const char* bad : badValues) {
      const std::string req =
          "POST /AVTransport/control HTTP/1.1\r\nHost: 127.0.0.1\r\n"
          "Content-Type: text/xml\r\nContent-Length: " +
          std::string(bad) + "\r\nConnection: close\r\n\r\n{}";
      const std::string resp = rawHttp(port, req);
      CHECK(has(resp, "400"));
      CHECK(has(resp, "Bad Request"));
    }
    const std::string okResp = rawHttp(
        port, "GET /desc.xml HTTP/1.1\r\nHost: 127.0.0.1\r\nContent-Length: \t 0 \t\r\n"
              "Connection: close\r\n\r\n");
    CHECK(has(okResp, "HTTP/1.1 200 OK"));
  }

  {
    const auto t0 = std::chrono::steady_clock::now();
    src.stop();
    const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                        std::chrono::steady_clock::now() - t0)
                        .count();
    CHECK(ms < 1500);
    src.stop();  // idempotent
  }

  consumer.shutdown();
  server.shutdown();
  std::printf("%s (%d failure(s))\n", g_fail ? "FAILED" : "ok", g_fail);
  return g_fail ? 1 : 0;
}
