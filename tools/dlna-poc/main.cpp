// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 ZackBeal
//
// Host-only DLNA renderer PoC. Advertises us on the LAN, accepts
// SetAVTransportURI calls, and prints what a controller pushes at us.
// Not for the PS5 yet; validates the protocol end-to-end on Linux.

#include <arpa/inet.h>
#include <ifaddrs.h>
#include <net/if.h>
#include <netinet/in.h>
#include <poll.h>
#include <signal.h>
#include <sys/socket.h>
#include <unistd.h>

#include <atomic>
#include <cerrno>
#include <memory>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

#include "audio/streaming_mp3.hpp"
#include "dlna/media_fetcher.hpp"
#include "dlna/renderer.hpp"
#include "dlna/ssdp.hpp"

namespace {

constexpr int kSsdpPort = 1900;
constexpr const char* kSsdpMcast = "239.255.255.250";

std::atomic<bool> gStop{false};

void onSignal(int) { gStop.store(true); }

// Pick the first non-loopback IPv4 address of a running interface.
std::string localIpv4() {
  ifaddrs* ifs = nullptr;
  if (getifaddrs(&ifs) != 0) return "127.0.0.1";
  std::string out = "127.0.0.1";
  for (ifaddrs* a = ifs; a; a = a->ifa_next) {
    if (!a->ifa_addr || a->ifa_addr->sa_family != AF_INET) continue;
    if (!(a->ifa_flags & IFF_UP) || !(a->ifa_flags & IFF_RUNNING)) continue;
    if (a->ifa_flags & IFF_LOOPBACK) continue;
    char buf[INET_ADDRSTRLEN]{};
    auto* sin = reinterpret_cast<sockaddr_in*>(a->ifa_addr);
    if (inet_ntop(AF_INET, &sin->sin_addr, buf, sizeof buf)) {
      out = buf;
      break;
    }
  }
  freeifaddrs(ifs);
  return out;
}

// Playback worker: on Play, fetch the current URL and stream it through the
// MP3 decoder. On Pause/Stop/new SetUri we set `stop_`, cancel the fetcher
// so a blocked recv() returns immediately, then join.
// Control methods (setUri/play/stop) are only called from one thread (the PoC's single HTTP accept loop).
class Player {
 public:
  explicit Player(FILE* pcmOut) : pcmOut_(pcmOut) {}
  ~Player() { stop(); }

  void setUri(std::string uri) {
    stop();
    std::lock_guard<std::mutex> lk(mu_);
    uri_ = std::move(uri);
  }

  void play() {
    stop();
    std::string uri;
    {
      std::lock_guard<std::mutex> lk(mu_);
      uri = uri_;
    }
    if (uri.empty()) {
      std::printf("[play] Play with no URI set, ignored\n");
      std::fflush(stdout);
      return;
    }
    stop_.store(false);
    fetcher_ = std::make_unique<sr::dlna::MediaFetcher>(sr::dlna::makePosixTransport());
    try {
      thread_ = std::thread([this, uri] { run(uri); });
    } catch (const std::exception& e) {
      std::printf("[play] failed to start worker: %s\n", e.what());
      std::fflush(stdout);
      stop_.store(true);
      fetcher_.reset();
    }
  }

  void stop() {
    stop_.store(true);
    if (fetcher_) fetcher_->cancel();
    if (thread_.joinable()) thread_.join();
    fetcher_.reset();
  }

 private:
  void run(const std::string& url) {
    std::printf("[play] fetching %s\n", url.c_str());
    std::fflush(stdout);

    sr::audio::StreamingMp3 dec;
    int64_t bytes = 0;
    int64_t frames = 0;
    bool reported = false;
    auto lastReport = std::chrono::steady_clock::now();

    bool aborted = false;
    auto res = fetcher_->fetch(url, [&](const uint8_t* p, size_t n) -> bool {
      if (stop_.load()) {
        aborted = true;
        return false;
      }
      if (!dec.push(p, n)) return false;
      bytes += int64_t(n);

      int16_t buf[4096];  // frames*channels interleaved
      for (;;) {
        const size_t ch = dec.channels() ? dec.channels() : 2;
        const size_t cap = sizeof buf / sizeof buf[0] / ch;
        const size_t got = dec.read(buf, cap);
        if (got == 0) break;
        frames += int64_t(got);
        if (pcmOut_) {
          const size_t writeCh = dec.channels();
          if (writeCh) std::fwrite(buf, sizeof(int16_t) * writeCh, got, pcmOut_);
        }
      }

      if (!reported && dec.ready()) {
        std::printf("[play] stream opened: %u Hz, %u ch\n",
                    unsigned(dec.rate()), unsigned(dec.channels()));
        std::fflush(stdout);
        reported = true;
      }
      const auto now = std::chrono::steady_clock::now();
      if (now - lastReport >= std::chrono::seconds(1)) {
        std::printf("[play] %lld bytes in, %lld PCM frames out\n",
                    (long long)bytes, (long long)frames);
        std::fflush(stdout);
        lastReport = now;
      }
      return true;
    });

    if (aborted) {
      std::printf("[play] stopped by user (%lld bytes in, %lld PCM frames out)\n",
                  (long long)bytes, (long long)frames);
      std::fflush(stdout);
      return;
    }

    dec.finish();
    int16_t buf[4096];
    const size_t ch = dec.channels() ? dec.channels() : 2;
    const size_t cap = sizeof buf / sizeof buf[0] / ch;
    for (;;) {
      const size_t got = dec.read(buf, cap);
      if (got == 0) break;
      frames += int64_t(got);
      if (pcmOut_) {
        const size_t writeCh = dec.channels();
        if (writeCh) std::fwrite(buf, sizeof(int16_t) * writeCh, got, pcmOut_);
      }
    }
    if (pcmOut_) std::fflush(pcmOut_);

    if (!res.ok && res.error == "canceled") {
      std::printf("[play] stopped by user (%lld bytes in, %lld PCM frames out)\n",
                  (long long)bytes, (long long)frames);
    } else if (!res.ok) {
      std::printf("[play] fetch failed: %s (http %d)\n",
                  res.error.c_str(), res.status.code);
    } else if (res.status.code / 100 != 2) {
      std::printf("[play] fetch http status %d (%lld bytes, %s)\n",
                  res.status.code, (long long)res.bytesReceived,
                  res.status.contentType.c_str());
    } else {
      std::printf("[play] done: %lld bytes in, %lld PCM frames out "
                  "(%u Hz, %u ch, %s)\n",
                  (long long)bytes, (long long)frames,
                  unsigned(dec.rate()), unsigned(dec.channels()),
                  res.status.contentType.c_str());
    }
    std::fflush(stdout);
  }

  FILE* pcmOut_;
  std::mutex mu_;
  std::string uri_;
  std::atomic<bool> stop_{false};
  std::thread thread_;
  std::unique_ptr<sr::dlna::MediaFetcher> fetcher_;
};

struct PlayingListener : sr::dlna::avtransport::Listener {
  std::mutex mu;
  Player* player;
  explicit PlayingListener(Player* p) : player(p) {}
  void onSetUri(std::string_view uri, std::string_view meta) override {
    std::lock_guard<std::mutex> lk(mu);
    std::printf("[dlna] SetAVTransportURI\n       URI:  %.*s\n",
                int(uri.size()), uri.data());
    if (!meta.empty()) {
      const size_t cap = meta.size() > 300 ? 300 : meta.size();
      std::printf("       META: %.*s%s\n", int(cap), meta.data(),
                  meta.size() > 300 ? " ..." : "");
    }
    std::fflush(stdout);
    player->setUri(std::string(uri));
  }
  void onPlay() override {
    std::printf("[dlna] Play\n"); std::fflush(stdout);
    player->play();
  }
  void onPause() override {
    std::printf("[dlna] Pause\n"); std::fflush(stdout);
    player->stop();
  }
  void onStop() override {
    std::printf("[dlna] Stop\n"); std::fflush(stdout);
    player->stop();
  }
};

int makeSsdpSocket() {
  const int s = socket(AF_INET, SOCK_DGRAM, 0);
  if (s < 0) return -1;
  const int one = 1;
  setsockopt(s, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
  setsockopt(s, SOL_SOCKET, SO_REUSEPORT, &one, sizeof one);
  sockaddr_in a{};
  a.sin_family = AF_INET;
  a.sin_addr.s_addr = htonl(INADDR_ANY);
  a.sin_port = htons(kSsdpPort);
  if (bind(s, reinterpret_cast<sockaddr*>(&a), sizeof a) != 0) {
    std::fprintf(stderr, "ssdp: bind :1900 failed: %s\n", std::strerror(errno));
    close(s);
    gStop.store(true);
    return -1;
  }
  ip_mreq mr{};
  mr.imr_multiaddr.s_addr = inet_addr(kSsdpMcast);
  mr.imr_interface.s_addr = htonl(INADDR_ANY);
  if (setsockopt(s, IPPROTO_IP, IP_ADD_MEMBERSHIP, &mr, sizeof mr) != 0) {
    std::fprintf(stderr, "ssdp: IP_ADD_MEMBERSHIP failed: %s\n", std::strerror(errno));
  }
  const unsigned char ttl = 4;
  setsockopt(s, IPPROTO_IP, IP_MULTICAST_TTL, &ttl, sizeof ttl);
  const unsigned char loop = 1;  // keep on so a controller on the same host sees us
  setsockopt(s, IPPROTO_IP, IP_MULTICAST_LOOP, &loop, sizeof loop);
  return s;
}

void sendTo(int s, const std::string& body, const sockaddr_in& to) {
  sendto(s, body.data(), body.size(), 0,
         reinterpret_cast<const sockaddr*>(&to), sizeof to);
}

sockaddr_in mcastAddr() {
  sockaddr_in a{};
  a.sin_family = AF_INET;
  a.sin_addr.s_addr = inet_addr(kSsdpMcast);
  a.sin_port = htons(kSsdpPort);
  return a;
}

void ssdpThread(sr::dlna::Ssdp& ssdp) {
  const int s = makeSsdpSocket();
  if (s < 0) return;
  const auto mc = mcastAddr();

  auto broadcast = [&](const std::vector<sr::dlna::SsdpPacket>& ps) {
    for (const auto& p : ps) sendTo(s, p.body, mc);
  };

  // Initial alive: send twice, 200 ms apart (UPnP recommends redundancy).
  broadcast(ssdp.alivePackets());
  std::this_thread::sleep_for(std::chrono::milliseconds(200));
  broadcast(ssdp.alivePackets());

  auto lastAlive = std::chrono::steady_clock::now();
  while (!gStop.load()) {
    pollfd pfd{s, POLLIN, 0};
    const int r = poll(&pfd, 1, 500);
    if (r > 0 && (pfd.revents & POLLIN)) {
      char buf[2048];
      sockaddr_in from{};
      socklen_t fl = sizeof from;
      const ssize_t n = recvfrom(s, buf, sizeof buf - 1, 0,
                                 reinterpret_cast<sockaddr*>(&from), &fl);
      if (n > 0) {
        buf[n] = '\0';
        for (const auto& reply : ssdp.onSearch(std::string_view(buf, size_t(n)))) {
          sendTo(s, reply.body, from);
        }
      }
    }
    const auto now = std::chrono::steady_clock::now();
    if (now - lastAlive > std::chrono::minutes(15)) {
      broadcast(ssdp.alivePackets());
      lastAlive = now;
    }
  }
  broadcast(ssdp.byebyePackets());
  close(s);
}

std::string readRequest(int fd) {
  std::string buf;
  char chunk[4096];
  while (buf.size() < 128 * 1024) {
    const ssize_t n = recv(fd, chunk, sizeof chunk, 0);
    if (n <= 0) break;
    buf.append(chunk, size_t(n));
    // Look for complete headers; if we have Content-Length, read that many
    // body bytes before returning. Lazy: parse once and act.
    const size_t hdrEnd = buf.find("\r\n\r\n");
    const size_t hdrEnd2 = buf.find("\n\n");
    const size_t end = hdrEnd != std::string::npos ? hdrEnd + 4
                       : hdrEnd2 != std::string::npos ? hdrEnd2 + 2
                       : std::string::npos;
    if (end == std::string::npos) continue;
    // Find Content-Length in the already-read headers (case-insensitive).
    size_t cl = 0;
    const std::string hdrs = buf.substr(0, end);
    for (size_t i = 0; i < hdrs.size();) {
      const size_t lineEnd = hdrs.find('\n', i);
      const std::string line =
          hdrs.substr(i, lineEnd == std::string::npos ? std::string::npos : lineEnd - i);
      i = lineEnd == std::string::npos ? hdrs.size() : lineEnd + 1;
      const size_t colon = line.find(':');
      if (colon == std::string::npos) continue;
      std::string name = line.substr(0, colon);
      for (auto& c : name) c = char(std::tolower(unsigned(c)));
      if (name == "content-length") {
        cl = size_t(std::strtoul(line.c_str() + colon + 1, nullptr, 10));
        break;
      }
    }
    if (buf.size() >= end + cl) return buf;
  }
  return buf;
}

void httpThread(sr::dlna::Renderer& r, int port) {
  const int s = socket(AF_INET, SOCK_STREAM, 0);
  if (s < 0) return;
  const int one = 1;
  setsockopt(s, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
  sockaddr_in a{};
  a.sin_family = AF_INET;
  a.sin_addr.s_addr = htonl(INADDR_ANY);
  a.sin_port = htons(uint16_t(port));
  if (bind(s, reinterpret_cast<sockaddr*>(&a), sizeof a) != 0) {
    std::fprintf(stderr, "http: bind :%d failed: %s\n", port, std::strerror(errno));
    close(s);
    gStop.store(true);
    return;
  }
  if (listen(s, 8) != 0) {
    close(s);
    return;
  }
  while (!gStop.load()) {
    pollfd pfd{s, POLLIN, 0};
    if (poll(&pfd, 1, 500) <= 0) continue;
    const int c = accept(s, nullptr, nullptr);
    if (c < 0) continue;
    const std::string raw = readRequest(c);
    const auto parsed = sr::dlna::http::parseRequest(raw);
    std::string resp;
    if (!parsed) {
      resp = sr::dlna::http::buildResponse(400, "Bad Request", {}, "");
    } else {
      resp = r.handle(parsed->req);
    }
    send(c, resp.data(), resp.size(), MSG_NOSIGNAL);
    close(c);
  }
  close(s);
}

}  // namespace

int main(int argc, char** argv) {
  std::string friendlyName = "Radio 305 PoC";
  int httpPort = 49200;
  std::string uuid = "uuid:11111111-2222-3333-4444-555555555555";
  std::string pcmPath;
  for (int i = 1; i < argc; ++i) {
    const std::string arg = argv[i];
    if ((arg == "-n" || arg == "--name") && i + 1 < argc) friendlyName = argv[++i];
    else if ((arg == "-p" || arg == "--port") && i + 1 < argc) {
      httpPort = std::atoi(argv[++i]);
      if (httpPort < 1 || httpPort > 65535) {
        std::fprintf(stderr, "port out of range: %d\n", httpPort);
        return 2;
      }
    }
    else if ((arg == "-u" || arg == "--uuid") && i + 1 < argc) {
      uuid = argv[++i];
      if (uuid.rfind("uuid:", 0) != 0) uuid = "uuid:" + uuid;
    }
    else if ((arg == "-o" || arg == "--pcm-out") && i + 1 < argc) {
      pcmPath = argv[++i];
    }
    else {
      std::fprintf(stderr,
                   "usage: %s [-n name] [-p port] [-u uuid] [-o out.pcm]\n"
                   "  binds UDP 1900 (SSDP) and TCP <port> for HTTP.\n"
                   "  -o writes decoded interleaved s16 PCM to <path>\n"
                   "     (play back with: ffplay -f s16le -ar <rate> -ac <ch> <path>)\n",
                   argv[0]);
      return arg == "-h" || arg == "--help" ? 0 : 2;
    }
  }

  signal(SIGINT, onSignal);
  signal(SIGTERM, onSignal);
  signal(SIGPIPE, SIG_IGN);
  std::setvbuf(stdout, nullptr, _IOLBF, 0);  // line-buffered even when piped

  const std::string ip = localIpv4();
  char loc[128];
  std::snprintf(loc, sizeof loc, "http://%s:%d/desc.xml", ip.c_str(), httpPort);

  sr::dlna::SsdpConfig sc{uuid, friendlyName, loc, 1800};
  sr::dlna::Ssdp ssdp(sc);

  sr::dlna::RendererConfig rc;
  rc.device.uuid = uuid;
  rc.device.friendlyName = friendlyName;
  FILE* pcmOut = nullptr;
  if (!pcmPath.empty()) {
    pcmOut = std::fopen(pcmPath.c_str(), "wb");
    if (!pcmOut) {
      std::fprintf(stderr, "cannot open pcm-out %s: %s\n",
                   pcmPath.c_str(), std::strerror(errno));
      return 2;
    }
  }
  Player player(pcmOut);
  PlayingListener listener(&player);
  sr::dlna::Renderer renderer(rc, &listener);

  std::printf("[dlna] %s\n       local ip: %s\n       http:     %s\n"
              "       uuid:     %s\n"
              "       ready.  Point a DLNA controller (phone, VLC, Plex, Windows \"Cast to\")\n"
              "       at this machine; it should appear as \"%s\".\n"
              "       Ctrl-C to quit.\n\n",
              friendlyName.c_str(), ip.c_str(), loc, uuid.c_str(), friendlyName.c_str());

  std::thread tSsdp(ssdpThread, std::ref(ssdp));
  std::thread tHttp(httpThread, std::ref(renderer), httpPort);
  tSsdp.join();
  tHttp.join();
  player.stop();
  if (pcmOut) std::fclose(pcmOut);
  std::printf("[dlna] bye.\n");
  return 0;
}
