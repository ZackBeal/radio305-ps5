// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 ZackBeal
#include "airplay_source.hpp"

#include <arpa/inet.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>
#ifndef SR_PS5
#include <ifaddrs.h>
#include <net/if.h>
#endif

#include <mbedtls/platform_util.h>

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <exception>
#include <functional>
#include <memory>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "../airplay/alac.hpp"
#include "../airplay/dmap.hpp"
#include "../airplay/jitter.hpp"
#include "../airplay/raop_crypto.hpp"
#include "../airplay/raop_session.hpp"
#include "../airplay/rtp.hpp"
#include "../airplay/rtsp.hpp"
#include "../airplay/sdp.hpp"
#include "../art/cover_art.hpp"
#include "../audio/resampler.hpp"
#include "../mdns/mdns_responder.hpp"
#include "../platform/platform.hpp"

#ifdef SR_PS5
extern "C" {
int sceNetCtlInit(void);
int sceNetCtlGetInfo(int code, void* info);  // code 14 = IP address char[16]
}
#endif

namespace ap = sr::airplay;

namespace sr {
// Defined in airplay/rtsp.cpp: parseRequest plus the incomplete/malformed
// distinction (parseRequest folds both into nullopt; the header stays unchanged).
namespace airplay::rtsp {
std::optional<ParseResult> parseRequestChecked(std::string_view buffer, bool* malformed);
}  // namespace airplay::rtsp

namespace {

constexpr uint32_t kOutRate = AirPlaySource::kRate;
constexpr int kSsdpPort = 1900;  // route-probe target only, as in the DLNA source
constexpr const char* kSsdpGroup = "239.255.255.250";
constexpr size_t kMaxRtspBytes = 4 * 1024 * 1024;
constexpr size_t kMaxCoverBytes = 2 * 1024 * 1024;
constexpr size_t kMaxRtpBytes = 4096;
constexpr int kPollSliceMs = 50;   // RTSP and connect loops: stop() is seen within this
constexpr int kUdpBusyMs = 10;     // UDP poll while recording
constexpr int kUdpIdleMs = 100;    // UDP poll while idle (stop() joins within this)

#ifdef MSG_NOSIGNAL
constexpr int kSendFlags = MSG_NOSIGNAL;
#else
constexpr int kSendFlags = 0;
#endif

bool validIpv4(const std::string& s) {
  in_addr a{};
  return ::inet_pton(AF_INET, s.c_str(), &a) == 1 && a.s_addr != 0;
}

// Same detection order as the DLNA source: explicit bindAddress, PS5
// sceNetCtlGetInfo(14), UDP route probe, getifaddrs (host), 127.0.0.1.
std::string detectLocalIpv4(const std::string& bindAddress) {
  if (validIpv4(bindAddress)) return bindAddress;
#ifdef SR_PS5
  {
    union {
      char s[16];
      unsigned char raw[512];
    } info;
    std::memset(&info, 0, sizeof info);
    ::sceNetCtlInit();  // may report "already initialised": not an error here
    if (::sceNetCtlGetInfo(14, &info) == 0) {
      info.s[sizeof(info.s) - 1] = '\0';
      if (validIpv4(info.s)) return std::string(info.s);
    }
  }
#endif
  // UDP-connect trick: no packet is sent, connect() only picks a route.
  {
    const int fd = ::socket(AF_INET, SOCK_DGRAM, 0);
    if (fd >= 0) {
      sockaddr_in a{};
      a.sin_family = AF_INET;
      a.sin_port = htons(kSsdpPort);
      ::inet_pton(AF_INET, kSsdpGroup, &a.sin_addr);
      if (::connect(fd, reinterpret_cast<sockaddr*>(&a), sizeof a) == 0) {
        sockaddr_in got{};
        socklen_t len = sizeof got;
        if (::getsockname(fd, reinterpret_cast<sockaddr*>(&got), &len) == 0) {
          char buf[INET_ADDRSTRLEN]{};
          if (::inet_ntop(AF_INET, &got.sin_addr, buf, sizeof buf) != nullptr &&
              validIpv4(buf)) {
            ::close(fd);
            return std::string(buf);
          }
        }
      }
      ::close(fd);
    }
  }
#ifndef SR_PS5
  {
    ifaddrs* ifs = nullptr;
    if (::getifaddrs(&ifs) == 0) {
      std::string out;
      for (ifaddrs* a = ifs; a != nullptr && out.empty(); a = a->ifa_next) {
        if (a->ifa_addr == nullptr || a->ifa_addr->sa_family != AF_INET) continue;
        if ((a->ifa_flags & IFF_UP) == 0 || (a->ifa_flags & IFF_RUNNING) == 0) continue;
        if ((a->ifa_flags & IFF_LOOPBACK) != 0) continue;
        char buf[INET_ADDRSTRLEN]{};
        const auto* sin = reinterpret_cast<const sockaddr_in*>(a->ifa_addr);
        if (::inet_ntop(AF_INET, &sin->sin_addr, buf, sizeof buf) != nullptr && validIpv4(buf)) {
          out = buf;
        }
      }
      ::freeifaddrs(ifs);
      if (!out.empty()) return out;
    }
  }
#endif
  return "127.0.0.1";
}

std::array<uint8_t, 4> ipv4Bytes(const std::string& ip) {
  in_addr a{};
  std::array<uint8_t, 4> out{};
  if (::inet_pton(AF_INET, ip.c_str(), &a) == 1) std::memcpy(out.data(), &a, out.size());
  return out;
}

uint64_t fnv1a(const std::string& s, uint64_t seed) {
  uint64_t h = 1469598103934665603ull ^ seed;
  for (const unsigned char c : s) {
    h ^= c;
    h *= 1099511628211ull;
  }
  return h;
}

// Stable locally-administered unicast MAC from the friendly name, so the
// advertised identity survives restarts without stored state.
std::array<uint8_t, 6> deriveMac(const std::string& friendlyName) {
  const uint64_t h = fnv1a(friendlyName, 0x52414f50ull);
  std::array<uint8_t, 6> mac{};
  for (size_t i = 0; i < mac.size(); ++i) mac[i] = static_cast<uint8_t>(h >> (8 * i));
  mac[0] = static_cast<uint8_t>((mac[0] & 0xFE) | 0x02);
  return mac;
}

std::string macHex(const std::array<uint8_t, 6>& mac) {
  char buf[13];
  std::snprintf(buf, sizeof buf, "%02X%02X%02X%02X%02X%02X", static_cast<unsigned>(mac[0]),
                static_cast<unsigned>(mac[1]), static_cast<unsigned>(mac[2]),
                static_cast<unsigned>(mac[3]), static_cast<unsigned>(mac[4]),
                static_cast<unsigned>(mac[5]));
  return std::string(buf);
}

void putBe32(uint8_t* p, uint32_t v) {
  p[0] = static_cast<uint8_t>(v >> 24);
  p[1] = static_cast<uint8_t>(v >> 16);
  p[2] = static_cast<uint8_t>(v >> 8);
  p[3] = static_cast<uint8_t>(v);
}

// 64-bit NTP timestamp (seconds since 1900, 32-bit fraction) for the timing reply.
void ntpNow(uint8_t* out) {
  using namespace std::chrono;
  const auto d = system_clock::now().time_since_epoch();
  const auto secs = duration_cast<seconds>(d);
  const auto nanos = static_cast<uint64_t>(duration_cast<nanoseconds>(d - secs).count());
  const uint32_t sec = static_cast<uint32_t>(secs.count()) + 2208988800u;
  const auto frac = static_cast<uint32_t>(nanos * 4294967296ull / 1000000000ull);
  putBe32(out, sec);
  putBe32(out + 4, frac);
}

// A source rate outside this range (or a channel count other than 1 or 2)
// must never reach the decoder or the resampler: the resampler divides by
// the rate and sizes its output from it, so a bogus SDP value (0 especially)
// would blow up or stall it. Such streams are dropped as undecodable.
bool validSourceFormat(uint32_t sampleRate, uint32_t channels) {
  return sampleRate >= 8000 && sampleRate <= 192000 && (channels == 1 || channels == 2);
}

// Stereo s16 at fromRate -> 48 kHz. The resampler keeps its own tail frame
// between calls, exactly as the DLNA source drives it.
std::vector<int16_t> resampleTo48k(LinearResampler& rs, uint32_t fromRate,
                                   const std::vector<int16_t>& pcm) {
  std::vector<int16_t> out;
  const size_t inFrames = pcm.size() / 2;
  size_t off = 0;
  while (off < inFrames) {
    const size_t inLeft = inFrames - off;
    std::vector<int16_t> buf((inLeft * kOutRate / fromRate + 8) * 2);
    size_t used = 0;
    const size_t made = rs.process(pcm.data() + off * 2, inLeft, buf.data(), buf.size() / 2, &used);
    out.insert(out.end(), buf.begin(), buf.begin() + static_cast<std::ptrdiff_t>(made * 2));
    if (used == 0) break;
    off += used;
  }
  return out;
}

// Bounded send: POLLOUT in short slices, 3 s total, abandoned on stop().
bool sendAll(int fd, const std::string& data, const std::atomic<bool>& stopping) {
  size_t sent = 0;
  const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(3);
  while (sent < data.size() && !stopping.load()) {
    if (std::chrono::steady_clock::now() >= deadline) return false;
    pollfd pfd{};
    pfd.fd = fd;
    pfd.events = POLLOUT;
    const int pr = ::poll(&pfd, 1, kPollSliceMs);
    if (pr < 0) {
      if (errno == EINTR) continue;
      return false;
    }
    if (pr == 0) continue;
    if ((pfd.revents & (POLLERR | POLLHUP | POLLNVAL)) != 0) return false;
    const ssize_t n = ::send(fd, data.data() + sent, data.size() - sent, kSendFlags);
    if (n < 0 && errno == EINTR) continue;
    if (n <= 0) return false;
    sent += static_cast<size_t>(n);
  }
  return sent == data.size();
}

// TCP listener on cfg.rtspPort (0 = ephemeral). Returns the fd or -1.
int listenTcp(const AirPlayConfig& cfg, uint16_t& portOut) {
  const int fd = ::socket(AF_INET, SOCK_STREAM, 0);
  if (fd < 0) return -1;
  const int one = 1;
  ::setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
  sockaddr_in a{};
  a.sin_family = AF_INET;
  a.sin_port = htons(cfg.rtspPort);
  a.sin_addr.s_addr = htonl(INADDR_ANY);
  if (validIpv4(cfg.bindAddress)) ::inet_pton(AF_INET, cfg.bindAddress.c_str(), &a.sin_addr);
  if (::bind(fd, reinterpret_cast<sockaddr*>(&a), sizeof a) != 0 || ::listen(fd, 4) != 0) {
    ::close(fd);
    return -1;
  }
  sockaddr_in got{};
  socklen_t gl = sizeof got;
  if (::getsockname(fd, reinterpret_cast<sockaddr*>(&got), &gl) != 0) {
    ::close(fd);
    return -1;
  }
  portOut = ntohs(got.sin_port);
  return fd;
}

// Ephemeral UDP socket on INADDR_ANY. Returns the fd or -1.
int bindUdpEphemeral(uint16_t& portOut) {
  const int fd = ::socket(AF_INET, SOCK_DGRAM, 0);
  if (fd < 0) return -1;
  sockaddr_in a{};
  a.sin_family = AF_INET;
  a.sin_addr.s_addr = htonl(INADDR_ANY);
  a.sin_port = 0;
  if (::bind(fd, reinterpret_cast<sockaddr*>(&a), sizeof a) != 0) {
    ::close(fd);
    return -1;
  }
  sockaddr_in got{};
  socklen_t len = sizeof got;
  if (::getsockname(fd, reinterpret_cast<sockaddr*>(&got), &len) != 0) {
    ::close(fd);
    return -1;
  }
  portOut = ntohs(got.sin_port);
  const int rcv = 256 * 1024;  // best effort: absorbs jitter bursts
  ::setsockopt(fd, SOL_SOCKET, SO_RCVBUF, &rcv, sizeof rcv);
  return fd;
}

}  // namespace

// One RTSP connection's state. The RTSP thread owns the setup fields; the UDP
// thread (started on SETUP) owns the packet path. jitMu_ guards the jitter
// buffer, which FLUSH and RECORD also touch from the RTSP thread.
struct AirPlaySource::Conn {
  explicit Conn(size_t jitterTarget) : jitter(jitterTarget) {}
  ~Conn() { closeUdp(); }
  Conn(const Conn&) = delete;
  Conn& operator=(const Conn&) = delete;

  void closeUdp() {
    udpStop.store(true);
    if (udp.joinable()) udp.join();
    for (int* fd : {&audioFd, &controlFd, &timingFd}) {
      if (*fd >= 0) ::close(*fd);
      *fd = -1;
    }
    // Wipe residual session keys/counters before the connection is torn down.
    mbedtls_platform_zeroize(key, sizeof key);
    mbedtls_platform_zeroize(iv, sizeof iv);
  }

  int audioFd = -1;
  int controlFd = -1;
  int timingFd = -1;
  uint16_t audioPort = 0;    // our ports, advertised in SETUP
  uint16_t controlPort = 0;
  uint16_t timingPort = 0;
  uint32_t peerNet = 0;      // RTSP peer IPv4, network byte order
  uint16_t clientControlPort = 0;  // from SETUP
  uint16_t clientTimingPort = 0;

  bool announced = false;
  bool encrypted = false;
  uint8_t payloadType = 96;
  uint8_t key[16] = {};
  uint8_t iv[16] = {};
  bool isAlac = false;
  bool decodable = false;
  uint8_t channels = 2;
  uint32_t sourceRate = 44100;
  uint32_t frameLength = 352;  // ALAC frames; silence length for a lost packet
  ap::AlacDecoder alac;
  std::unique_ptr<LinearResampler> resampler;

  std::mutex jitMu;
  ap::JitterBuffer jitter;

  std::atomic<bool> recording{false};
  std::atomic<bool> udpStop{false};
  std::thread udp;
};

AirPlaySource::AirPlaySource(AirPlayConfig cfg, PcmPipeline& pipe, StatusFn onStatus,
                             CoverFn onCover)
    : cfg_(std::move(cfg)),
      pipe_(pipe),
      onStatus_(std::move(onStatus)),
      onCover_(std::move(onCover)) {}

AirPlaySource::~AirPlaySource() { stop(); }

bool AirPlaySource::start() {
  std::lock_guard<std::mutex> lk(stopMu_);
  if (running_.exchange(true)) return true;
  stopping_.store(false);

  const std::string ip = detectLocalIpv4(cfg_.bindAddress);
  {
    std::lock_guard<std::mutex> ipLk(ipMu_);
    localIp_ = ip;
  }
  mac_ = cfg_.mac;
  bool macZero = true;
  for (const uint8_t b : mac_) {
    if (b != 0) macZero = false;
  }
  if (macZero) mac_ = deriveMac(cfg_.friendlyName);

  uint16_t port = 0;
  const int fd = listenTcp(cfg_, port);
  if (fd < 0) {
    logf("airplay: rtsp listen on :%u failed", static_cast<unsigned>(cfg_.rtspPort));
    running_.store(false);
    return false;
  }
  listenFd_.store(fd);
  boundPort_.store(static_cast<int>(port));

  if (cfg_.advertiseMdns) {
    in_addr addr{};
    ::inet_pton(AF_INET, ip.c_str(), &addr);
    sr::mdns::MdnsResponder::Config mc;
    const std::string hex = macHex(mac_);
    mc.service.instance = hex + "@" + cfg_.friendlyName;
    mc.service.serviceType = "_raop._tcp.local";
    mc.service.hostname = hex + ".local";
    mc.service.ipv4 = ntohl(addr.s_addr);
    mc.service.port = port;
    mc.service.txt = {"txtvers=1", "ch=2",     "cn=0,1",       "et=0,1",    "md=0,1,2",
                      "pw=false",  "sr=44100", "ss=16",        "tp=UDP",    "vn=65537",
                      "vs=105.1",  "am=AirPort4,107", "ek=1",  "sf=0x4",    "da=true"};
    mc.mdnsPort = cfg_.mdnsPort;
    mdns_ = std::make_unique<sr::mdns::MdnsResponder>();
    // The sender's DACP service is resolved from these responses: wired before the socket starts.
    mdns_->setResponseCallback([this](const uint8_t* pkt, size_t len, uint32_t srcIpNet) {
      dacp_.onMdnsResponse(pkt, len, srcIpNet);
    });
    if (!mdns_->start(mc)) {
      logf("airplay: mDNS advertisement failed, RTSP still runs");
      mdns_.reset();
    }
  }

  // DACP: queries go out on the mDNS responder (when it runs) and resolution sets canSkip.
  // Callbacks are wired before the worker starts. Neither callback holds a lock of ours
  // when it calls out: updateStatus releases mu_ before it notifies.
  dacp_.setCallbacks(
      [this](const std::string& qname, uint32_t peerNet) {
        sr::mdns::MdnsResponder* m = mdns_.get();
        if (!cfg_.advertiseMdns || m == nullptr) return;
        m->sendQuery(sr::mdns::buildQuery(qname, sr::mdns::kTypeSrv, false), 0);  // multicast
        m->sendQuery(sr::mdns::buildQuery(qname, sr::mdns::kTypeSrv, true), peerNet);  // unicast (QU)
      },
      [this](bool ready) {
        updateStatus([this, ready](AirPlayStatus&) { dacpReady_ = ready; });
      });

  // Both workers start inside the try: a thread-creation failure unwinds DACP and mDNS too.
  try {
    dacp_.start();
    rtspThread_ = std::thread(&AirPlaySource::rtspLoop, this);
  } catch (const std::exception& e) {
    logf("airplay: failed to start a worker thread: %s", e.what());
    dacp_.stop();  // safe even when dacp_.start() never ran
    if (mdns_) {
      mdns_->stop();
      mdns_.reset();
    }
    ::close(fd);
    listenFd_.store(-1);
    boundPort_.store(0);
    running_.store(false);
    return false;
  }
  logf("airplay: %s at rtsp://%s:%u", cfg_.friendlyName.c_str(), ip.c_str(),
       static_cast<unsigned>(port));
  return true;
}

void AirPlaySource::stop() {
  std::lock_guard<std::mutex> lk(stopMu_);
  if (!running_.load()) return;
  stopping_.store(true);
  // Order matters: the mDNS feed is cut first, then the DACP worker (its queries need mDNS)
  // is joined, then mDNS itself. The RTSP thread goes last, and its own DACP session
  // teardown runs inside that join, so no callback outlives stop().
  if (mdns_) mdns_->setResponseCallback(nullptr);
  dacp_.stop();
  if (mdns_) {
    mdns_->stop();  // sends the byebye and joins its thread
    mdns_.reset();
  }
  // The RTSP thread notices stopping_ within a poll slice, and closes its
  // connection (joining the UDP thread) before it exits.
  if (rtspThread_.joinable()) rtspThread_.join();
  const int fd = listenFd_.exchange(-1);
  if (fd >= 0) ::close(fd);
  running_.store(false);
}

void AirPlaySource::setActive(bool active) { active_.store(active); }

void AirPlaySource::setPaused(bool paused) {
  paused_.store(paused);
  updateStatus([paused](AirPlayStatus& st) { st.paused = paused; });
  // Mirrors the pause on the sending device. Non-blocking; no-op without a DACP session.
  dacp_.sendCommand(paused ? "pause" : "play");
}

void AirPlaySource::next() { dacp_.sendCommand("nextitem"); }

void AirPlaySource::previous() { dacp_.sendCommand("previtem"); }

std::string AirPlaySource::localIp() const {
  {
    std::lock_guard<std::mutex> lk(ipMu_);
    if (!localIp_.empty()) return localIp_;
  }
  return detectLocalIpv4(cfg_.bindAddress);
}

AirPlayStatus AirPlaySource::status() const {
  std::lock_guard<std::mutex> lk(mu_);
  return status_;
}

std::vector<uint8_t> AirPlaySource::cover() const {
  std::lock_guard<std::mutex> lk(mu_);
  return cover_;
}

void AirPlaySource::updateStatus(const std::function<void(AirPlayStatus&)>& mutate) {
  AirPlayStatus snap;
  uint64_t seq = 0;
  {
    std::lock_guard<std::mutex> lk(mu_);
    mutate(status_);
    // Derived here so every path agrees: skipping needs a live connection and DACP.
    status_.canSkip = status_.connected && dacpReady_;
    snap = status_;
    seq = ++statusSeq_;
  }
  notifyStatus(snap, seq);
}

void AirPlaySource::notifyStatus(const AirPlayStatus& st, uint64_t seq) {
  std::lock_guard<std::mutex> cbLock(cbMu_);
  if (seq <= deliveredStatusSeq_) return;
  deliveredStatusSeq_ = seq;
  if (!onStatus_) return;
  try {
    onStatus_(st);
  } catch (...) {
    logf("airplay: status callback threw");
  }
}

void AirPlaySource::setCover(std::vector<uint8_t> rgba) {
  uint64_t seq = 0;
  {
    std::lock_guard<std::mutex> lk(mu_);
    if (rgba.empty() && cover_.empty()) return;
    cover_ = rgba;
    seq = ++coverSeq_;
  }
  notifyCover(rgba, seq);
}

void AirPlaySource::notifyCover(const std::vector<uint8_t>& rgba, uint64_t seq) {
  std::lock_guard<std::mutex> cbLock(cbMu_);
  if (seq <= deliveredCoverSeq_) return;
  deliveredCoverSeq_ = seq;
  if (!onCover_) return;
  try {
    onCover_(rgba);
  } catch (...) {
    logf("airplay: cover callback threw");
  }
}

void AirPlaySource::resetConnection() {
  updateStatus([](AirPlayStatus& st) {
    st.connected = false;
    st.playing = false;
    st.title.clear();
    st.artist.clear();
    st.album.clear();
  });
  setCover({});
}

void AirPlaySource::setCallbacks(StatusFn onStatus, CoverFn onCover) {
  std::lock_guard<std::mutex> cbLock(cbMu_);
  onStatus_ = std::move(onStatus);
  onCover_ = std::move(onCover);
  AirPlayStatus st;
  uint64_t stSeq = 0;
  std::vector<uint8_t> cov;
  uint64_t covSeq = 0;
  {
    std::lock_guard<std::mutex> lk(mu_);  // snapshot both once, under mu_
    st = status_;
    stSeq = statusSeq_;
    cov = cover_;
    covSeq = coverSeq_;
  }
  // The replayed snapshot counts as delivered: in-flight notifies carrying
  // these (or older) seqs are suppressed instead of redelivered.
  deliveredStatusSeq_ = stSeq;
  deliveredCoverSeq_ = covSeq;
  if (stSeq != 0 && onStatus_) {
    try {
      onStatus_(st);
    } catch (...) {
      logf("airplay: status callback threw");
    }
  }
  if (!cov.empty() && onCover_) {
    try {
      onCover_(cov);
    } catch (...) {
      logf("airplay: cover callback threw");
    }
  }
}

AirPlaySource::Pending AirPlaySource::acceptClient(int listenFd) {
  sockaddr_in peer{};
  socklen_t len = sizeof peer;
  const int fd = ::accept(listenFd, reinterpret_cast<sockaddr*>(&peer), &len);
  if (fd < 0) return Pending{};
  const int one = 1;
  ::setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof one);
  Pending p;
  p.fd = fd;
  p.peerNet = peer.sin_addr.s_addr;
  return p;
}

void AirPlaySource::rtspLoop() {
  Pending pending;
  while (!stopping_.load()) {
    if (pending.fd < 0) {
      const int lfd = listenFd_.load();
      if (lfd < 0) break;
      pollfd p{};
      p.fd = lfd;
      p.events = POLLIN;
      const int r = ::poll(&p, 1, kPollSliceMs);
      if (r <= 0 || (p.revents & POLLIN) == 0) continue;
      pending = acceptClient(lfd);
      if (pending.fd < 0) continue;
    }
    pending = serveConnection(pending);
  }
  if (pending.fd >= 0) ::close(pending.fd);
}

bool AirPlaySource::openUdp(Conn& c) {
  c.audioFd = bindUdpEphemeral(c.audioPort);
  c.controlFd = bindUdpEphemeral(c.controlPort);
  c.timingFd = bindUdpEphemeral(c.timingPort);
  if (c.audioFd < 0 || c.controlFd < 0 || c.timingFd < 0) {
    c.closeUdp();
    return false;
  }
  return true;
}

AirPlaySource::Pending AirPlaySource::serveConnection(Pending pending) {
  Conn conn(cfg_.jitterTargetPackets);
  conn.peerNet = pending.peerNet;
  if (!openUdp(conn)) {
    logf("airplay: could not open the UDP sockets, client refused");
    ::close(pending.fd);
    return Pending{};
  }
  // paused_ is changed only by setPaused: a pause outlives its sender, so a new session
  // never plays (or shows as playing) while the listener has the input paused.

  ap::SessionConfig sc;
  sc.localIpv4 = ipv4Bytes(localIp());
  sc.mac = mac_;
  sc.serverPort = conn.audioPort;
  sc.controlPort = conn.controlPort;
  sc.timingPort = conn.timingPort;

  ap::SessionCallbacks cb;
  cb.onAnnounce = [this, &conn](const ap::SdpInfo& info, const uint8_t key[16],
                                const uint8_t iv[16], bool encrypted) {
    conn.announced = true;
    conn.encrypted = encrypted;
    conn.payloadType = info.payloadType;
    std::memcpy(conn.key, key, sizeof conn.key);
    std::memcpy(conn.iv, iv, sizeof conn.iv);
    conn.isAlac = info.codec == "AppleLossless";
    conn.decodable = false;
    if (conn.isAlac) {
      conn.frameLength = info.alac.frameLength;
      conn.sourceRate = info.alac.sampleRate;
      conn.channels = info.alac.channels;
      conn.decodable = validSourceFormat(conn.sourceRate, conn.channels) && conn.alac.init(info.alac);
    } else if (info.codec == "L16") {
      conn.channels = info.channels;
      conn.sourceRate = info.sampleRate;
      conn.decodable = validSourceFormat(conn.sourceRate, conn.channels);
      conn.frameLength = 352;
    }
    conn.resampler.reset();
    if (conn.decodable && conn.sourceRate != 0 && conn.sourceRate != kOutRate) {
      conn.resampler = std::make_unique<LinearResampler>(conn.sourceRate, kOutRate);
    }
    if (!conn.decodable) {
      logf("airplay: unsupported audio (%s), its packets are dropped", info.codec.c_str());
    }
    updateStatus([](AirPlayStatus& st) {
      st.connected = true;
      st.playing = false;
      st.title.clear();
      st.artist.clear();
      st.album.clear();
    });
  };
  cb.onSetup = [this, &conn](uint16_t control, uint16_t timing) {
    conn.clientControlPort = control;
    conn.clientTimingPort = timing;
    if (conn.udp.joinable()) return;
    try {
      conn.udp = std::thread(&AirPlaySource::udpLoop, this, std::ref(conn));
    } catch (const std::exception& e) {
      logf("airplay: failed to start the UDP worker: %s", e.what());
    }
  };
  cb.onRecord = [this, &conn](bool hasSeq, uint16_t seq, uint32_t) {
    {
      std::lock_guard<std::mutex> lk(conn.jitMu);
      conn.jitter.reset();
      if (hasSeq) conn.jitter.flush(seq);
    }
    conn.recording.store(true);
    // paused_ is left alone: RECORD never resumes playback, only setPaused(false) does.
    // iOS may only advertise its DACP service by now: give resolution a fresh budget.
    dacp_.refresh();
    updateStatus([](AirPlayStatus& st) { st.playing = true; });
    if (active_.load()) pipe_.requestFlush();
  };
  cb.onFlush = [this, &conn](bool hasSeq, uint16_t seq, uint32_t) {
    if (hasSeq) {
      std::lock_guard<std::mutex> lk(conn.jitMu);
      conn.jitter.flush(seq);
    }
    if (active_.load()) pipe_.requestFlush();
  };
  cb.onMetadata = [this](const ap::TrackMeta& m) {
    updateStatus([&m](AirPlayStatus& st) {
      st.title = m.title;
      st.artist = m.artist;
      st.album = m.album;
    });
  };
  cb.onCover = [this](std::string_view, const uint8_t* data, size_t len) {
    if (data == nullptr || len == 0) {
      setCover({});
      return;
    }
    if (len > kMaxCoverBytes) {
      logf("airplay: cover art too large (%zu bytes), dropped", len);
      setCover({});
      return;
    }
    std::vector<uint8_t> rgba;
    std::string err;
    if (!decodeCover(data, len, rgba, err)) {
      logf("airplay: cover decode failed: %s", err.c_str());
      setCover({});
      return;
    }
    setCover(std::move(rgba));
  };
  // cb.onVolume deliberately left unset: the sender's volume slider is ignored
  // (fixed unity digital PCM, like Spotify), but RaopSession still answers
  // SET_PARAMETER volume with 200 OK so the sender stays happy.
  cb.onTeardown = [this, &conn]() {
    conn.recording.store(false);
    dacp_.clearSession();  // fires onReady(false): canSkip drops with it
    updateStatus([](AirPlayStatus& st) { st.playing = false; });
  };
  // The DACP identity of the sender. Its port comes from mDNS, or from the test override.
  cb.onDacp = [this, &conn](const std::string& dacpId, const std::string& activeRemote) {
    dacp_.setSession(conn.peerNet, dacpId, activeRemote, cfg_.dacpPortOverride);
  };

  ap::RaopSession session(sc, std::move(cb));
  const int fd = pending.fd;
  std::string buf;
  std::vector<char> chunk(16 * 1024);
  Pending next;
  bool done = false;
  while (!done && !stopping_.load()) {
    pollfd fds[2] = {};
    fds[0].fd = fd;
    fds[0].events = POLLIN;
    const int lfd = listenFd_.load();
    fds[1].fd = lfd;
    fds[1].events = POLLIN;
    const int r = ::poll(fds, lfd >= 0 ? 2 : 1, kPollSliceMs);
    if (r < 0) {
      if (errno == EINTR) continue;
      break;
    }
    if (lfd >= 0 && (fds[1].revents & POLLIN) != 0) {
      Pending newer = acceptClient(lfd);
      if (newer.fd >= 0) {
        logf("airplay: a new client supersedes the previous one");
        next = newer;
        break;
      }
    }
    if (r == 0 || (fds[0].revents & (POLLIN | POLLHUP | POLLERR)) == 0) continue;
    const ssize_t n = ::recv(fd, chunk.data(), chunk.size(), 0);
    if (n < 0) {
      if (errno == EINTR || errno == EAGAIN) continue;
      break;
    }
    if (n == 0) break;
    buf.append(chunk.data(), static_cast<size_t>(n));
    while (!done && !stopping_.load()) {
      bool malformed = false;
      const auto parsed = ap::rtsp::parseRequestChecked(buf, &malformed);
      if (!parsed) {
        if (malformed) {  // malformed request: answer 400 and drop the connection
          logf("airplay: malformed RTSP request, client dropped");
          sendAll(fd, ap::rtsp::buildResponse(400, "Bad Request", {}, ""), stopping_);
          done = true;
        }
        break;  // incomplete: buffer more bytes
      }
      const std::string resp = session.handleRequest(parsed->req);
      buf.erase(0, parsed->bytesConsumed);
      if (!sendAll(fd, resp, stopping_)) {
        done = true;
      } else if (session.closed()) {
        done = true;
      }
    }
    if (!done && buf.size() > kMaxRtspBytes) {
      logf("airplay: RTSP input over %zu bytes, client dropped", kMaxRtspBytes);
      done = true;
    }
  }

  ::close(fd);
  conn.closeUdp();
  dacp_.clearSession();  // no remote control once this sender is gone (or superseded)
  if (conn.announced) resetConnection();
  return next;
}

void AirPlaySource::udpLoop(Conn& c) {
  std::vector<uint8_t> buf(kMaxRtpBytes);
  while (!c.udpStop.load() && !stopping_.load()) {
    pollfd fds[3] = {};
    fds[0].fd = c.audioFd;
    fds[0].events = POLLIN;
    fds[1].fd = c.controlFd;
    fds[1].events = POLLIN;
    fds[2].fd = c.timingFd;
    fds[2].events = POLLIN;
    const int timeout = c.recording.load() ? kUdpBusyMs : kUdpIdleMs;
    const int r = ::poll(fds, 3, timeout);
    if (r > 0) {
      for (int i = 0; i < 3; ++i) {
        if ((fds[i].revents & POLLIN) == 0) continue;
        sockaddr_in from{};
        socklen_t fromLen = sizeof from;
        const ssize_t n = ::recvfrom(fds[i].fd, buf.data(), buf.size(), 0,
                                     reinterpret_cast<sockaddr*>(&from), &fromLen);
        if (n <= 0) continue;
        // Only the RTSP peer may drive audio, control or timing: drop any
        // datagram from another address before it reaches a handler.
        if (from.sin_addr.s_addr != c.peerNet) continue;
        const size_t len = static_cast<size_t>(n);
        if (i == 0) {
          ingestRtp(c, buf.data(), len);
        } else if (i == 1) {
          onControlPacket(c, buf.data(), len);
        } else {
          onTimingPacket(c, buf.data(), len, from);
        }
      }
    }
    popReady(c);
  }
}

void AirPlaySource::ingestRtp(Conn& c, const uint8_t* data, size_t len) {
  if (!c.recording.load() || !c.decodable) return;
  const auto pkt = ap::rtp::parse(data, len);
  if (!pkt || pkt->header.payloadType != c.payloadType) return;
  std::vector<uint8_t> payload(pkt->payload, pkt->payload + pkt->payloadSize);
  if (c.encrypted &&
      !ap::decryptAudioPacket(c.key, c.iv, payload.data(), payload.size(), payload.data())) {
    return;
  }
  std::vector<ap::ResendRange> missing;
  {
    std::lock_guard<std::mutex> lk(c.jitMu);
    c.jitter.push(pkt->header.sequence, pkt->header.timestamp, payload.data(), payload.size(),
                  &missing);
  }
  for (const auto& r : missing) sendResend(c, r.firstSeq, r.count);
}

void AirPlaySource::onControlPacket(Conn& c, const uint8_t* data, size_t len) {
  if (len < 4) return;
  const uint8_t pt = data[1] & 0x7F;
  // Resend reply (pt 86): a 4-byte header, then the original RTP packet.
  if (pt == 86) ingestRtp(c, data + 4, len - 4);
}

void AirPlaySource::onTimingPacket(Conn& c, const uint8_t* data, size_t len,
                                   const sockaddr_in& from) {
  if (len < 32 || (data[1] & 0x7F) != 82) return;  // timing request (pt 82)
  uint8_t reply[32];
  std::memcpy(reply, data, sizeof reply);
  reply[1] = static_cast<uint8_t>(0x80 | 83);  // timing reply (pt 83)
  // Originate timestamp: echo the client's transmit timestamp (request
  // bytes 24..31), not its reference timestamp (bytes 8..15).
  std::memcpy(reply + 8, data + 24, 8);
  ntpNow(reply + 16);  // receive timestamp
  ntpNow(reply + 24);  // send timestamp
  (void)::sendto(c.timingFd, reply, sizeof reply, 0, reinterpret_cast<const sockaddr*>(&from),
                 sizeof from);
}

void AirPlaySource::sendResend(const Conn& c, uint16_t firstSeq, uint16_t count) {
  if (c.controlFd < 0 || c.clientControlPort == 0) return;
  // Resend request (pt 85): 8 bytes, the missing sequence range.
  uint8_t req[8] = {0x80, static_cast<uint8_t>(0x80 | 85), 0x00, 0x01, 0, 0, 0, 0};
  req[4] = static_cast<uint8_t>(firstSeq >> 8);
  req[5] = static_cast<uint8_t>(firstSeq & 0xFF);
  req[6] = static_cast<uint8_t>(count >> 8);
  req[7] = static_cast<uint8_t>(count & 0xFF);
  sockaddr_in to{};
  to.sin_family = AF_INET;
  to.sin_port = htons(c.clientControlPort);
  to.sin_addr.s_addr = c.peerNet;
  (void)::sendto(c.controlFd, req, sizeof req, 0, reinterpret_cast<const sockaddr*>(&to),
                 sizeof to);
}

void AirPlaySource::popReady(Conn& c) {
  std::vector<int16_t> pcm;
  for (;;) {
    ap::PopResult res;
    {
      std::lock_guard<std::mutex> lk(c.jitMu);
      res = c.jitter.pop();
    }
    if (res.status == ap::PopStatus::Waiting) return;
    if (res.status == ap::PopStatus::Ready) {
      if (!decodeFrame(c, res.data, pcm)) continue;  // corrupt packet: skip it
    } else {
      pcm.assign(static_cast<size_t>(c.frameLength) * 2, 0);  // lost packet plays as silence
    }
    emit(c, pcm);
  }
}

bool AirPlaySource::decodeFrame(Conn& c, const std::vector<uint8_t>& data,
                                std::vector<int16_t>& pcm) {
  if (!validSourceFormat(c.sourceRate, c.channels)) return false;
  if (c.isAlac) return c.alac.decodePacket(data.data(), data.size(), pcm);
  return ap::decodeL16Packet(data.data(), data.size(), c.channels, pcm);
}

void AirPlaySource::emit(Conn& c, std::vector<int16_t>& pcm) {
  // Gated: while inactive or paused the decoded audio is dropped, never queued.
  if (pcm.empty() || !active_.load() || paused_.load()) return;
  if (!validSourceFormat(c.sourceRate, c.channels)) return;
  std::vector<int16_t> out;
  if (c.resampler) {
    out = resampleTo48k(*c.resampler, c.sourceRate, pcm);
  } else {
    out = pcm;
  }
  if (out.empty()) return;
  // Live audio: anything the pipeline refuses is dropped, never retried.
  (void)pipe_.pushInput(reinterpret_cast<const uint8_t*>(out.data()),
                        out.size() * sizeof(int16_t));
}

}  // namespace sr
