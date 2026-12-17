// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 ZackBeal
#include "dlna_source.hpp"

#include <arpa/inet.h>
#include <netinet/in.h>
#include <poll.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>
#ifndef SR_PS5
#include <ifaddrs.h>
#include <net/if.h>
#endif

#include <algorithm>
#include <atomic>
#include <cctype>
#include <cerrno>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <exception>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "../art/cover_art.hpp"
#include "../audio/resampler.hpp"
#include "../audio/streaming_audio.hpp"
#include "../dlna/soap.hpp"
#include "../platform/platform.hpp"

#ifdef SR_PS5
extern "C" {
int sceNetCtlInit(void);
int sceNetCtlGetInfo(int code, void* info);  // code 14 = IP address char[16]
}
#endif

namespace sr {
namespace {

constexpr int kSsdpPort = 1900;
constexpr const char* kSsdpGroup = "239.255.255.250";
constexpr size_t kMaxRequestBytes = 128 * 1024;
constexpr size_t kMaxArtBytes = 2 * 1024 * 1024;

#ifdef MSG_NOSIGNAL
constexpr int kSendFlags = MSG_NOSIGNAL;
#else
constexpr int kSendFlags = 0;
#endif

bool validIpv4(const std::string& s) {
  in_addr a{};
  return ::inet_pton(AF_INET, s.c_str(), &a) == 1 && a.s_addr != 0;
}

// Canonical IPv4 text from inet_ntop/detectLocalIpv4 starts "127." iff it is
// in the loopback /8.
bool isLoopbackIpv4(const std::string& s) { return s.rfind("127.", 0) == 0; }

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
  // UDP-connect trick: no packet is ever sent, connect() just picks a route.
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
        if (::inet_ntop(AF_INET, &sin->sin_addr, buf, sizeof buf) != nullptr &&
            validIpv4(buf)) {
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

uint64_t fnv1a(const std::string& s, uint64_t seed) {
  uint64_t h = 1469598103934665603ull ^ seed;
  for (const unsigned char c : s) {
    h ^= c;
    h *= 1099511628211ull;
  }
  return h;
}

// Deterministic RFC 4122 style UUID (version 4 / variant bits set for shape)
// derived from the friendly name, so the renderer keeps its identity across
// restarts without any stored state.
std::string makeUuid(const std::string& friendlyName) {
  uint8_t b[16]{};
  const uint64_t h1 = fnv1a(friendlyName, 0);
  const uint64_t h2 = fnv1a(friendlyName, 0x9e3779b97f4a7c15ull);
  std::memcpy(b, &h1, 8);
  std::memcpy(b + 8, &h2, 8);
  b[6] = static_cast<uint8_t>((b[6] & 0x0f) | 0x40);  // version 4
  b[8] = static_cast<uint8_t>((b[8] & 0x3f) | 0x80);  // variant 10xx
  char buf[64];
  std::snprintf(buf, sizeof buf,
                "%02x%02x%02x%02x-%02x%02x-%02x%02x-%02x%02x-%02x%02x%02x%02x%02x%02x",
                b[0], b[1], b[2], b[3], b[4], b[5], b[6], b[7], b[8], b[9], b[10], b[11],
                b[12], b[13], b[14], b[15]);
  return std::string(buf);
}

std::string normaliseUuid(const std::string& uuid, const std::string& friendlyName) {
  std::string id = uuid;
  if (id.rfind("uuid:", 0) == 0) id.erase(0, 5);
  if (id.empty()) id = makeUuid(friendlyName);
  return "uuid:" + id;
}

int hexVal(char c) {
  if (c >= '0' && c <= '9') return c - '0';
  if (c >= 'a' && c <= 'f') return c - 'a' + 10;
  if (c >= 'A' && c <= 'F') return c - 'A' + 10;
  return -1;
}

// Fallback display title from a media URL: path basename with the query (and
// fragment) stripped and percent escapes (at least %20) decoded.
std::string titleFromUrl(const std::string& url) {
  std::string path = url;
  const size_t scheme = path.find("://");
  if (scheme != std::string::npos) {
    const size_t slash = path.find('/', scheme + 3);
    path = slash == std::string::npos ? std::string() : path.substr(slash);
  }
  const size_t cut = path.find_first_of("?#");
  if (cut != std::string::npos) path.erase(cut);
  const size_t slash = path.rfind('/');
  std::string base = slash == std::string::npos ? path : path.substr(slash + 1);
  std::string out;
  for (size_t i = 0; i < base.size(); ++i) {
    if (base[i] == '%' && i + 2 < base.size()) {
      const int hi = hexVal(base[i + 1]);
      const int lo = hexVal(base[i + 2]);
      if (hi >= 0 && lo >= 0) {
        out += static_cast<char>(hi * 16 + lo);
        i += 2;
        continue;
      }
    }
    out += base[i];
  }
  return out;
}

bool sendAll(int fd, const std::string& data, const std::atomic<bool>& stopping) {
  size_t sent = 0;
  const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(1500);
  while (sent < data.size() && !stopping.load()) {
    if (std::chrono::steady_clock::now() >= deadline) return false;
    pollfd pfd{};
    pfd.fd = fd;
    pfd.events = POLLOUT;
    const int pr = ::poll(&pfd, 1, 200);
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

// Pull one request off the socket: headers plus Content-Length body, capped
// at 128 KiB. Polls in 200 ms slices with a 1500 ms total deadline so neither
// a stalled/slow-loris client nor shutdown can wedge the HTTP server thread.
std::string readRequest(int fd, const std::atomic<bool>& stopping) {
  std::string buf;
  char chunk[4096];
  const auto started = std::chrono::steady_clock::now();
  auto lastActivity = started;
  while (buf.size() < kMaxRequestBytes && !stopping.load()) {
    const auto now = std::chrono::steady_clock::now();
    if (now - started >= std::chrono::milliseconds(1500)) break;
    pollfd pfd{};
    pfd.fd = fd;
    pfd.events = POLLIN;
    const int pr = ::poll(&pfd, 1, 200);
    if (pr < 0) {
      if (errno == EINTR) continue;
      break;
    }
    if (pr == 0) {
      if (std::chrono::steady_clock::now() - lastActivity >= std::chrono::milliseconds(1500)) break;
      continue;
    }
    if ((pfd.revents & (POLLIN | POLLHUP | POLLERR)) == 0) continue;
    const size_t want = std::min(sizeof chunk, kMaxRequestBytes - buf.size());
    const ssize_t n = ::recv(fd, chunk, want, 0);
    if (n < 0) {
      if (errno == EINTR) continue;
      break;
    }
    if (n == 0) break;
    lastActivity = std::chrono::steady_clock::now();
    buf.append(chunk, static_cast<size_t>(n));
    const size_t e1 = buf.find("\r\n\r\n");
    const size_t e2 = buf.find("\n\n");
    const size_t end = e1 != std::string::npos ? e1 + 4
                       : e2 != std::string::npos ? e2 + 2
                                                 : std::string::npos;
    if (end == std::string::npos) {
      if (buf.size() == kMaxRequestBytes) return std::string{};  // headers never finished: 400
      continue;
    }
    size_t cl = 0;
    bool malformed = false;
    const std::string hdrs = buf.substr(0, end);
    for (size_t i = 0; i < hdrs.size();) {
      const size_t lineEnd = hdrs.find('\n', i);
      const std::string line =
          hdrs.substr(i, lineEnd == std::string::npos ? std::string::npos : lineEnd - i);
      i = lineEnd == std::string::npos ? hdrs.size() : lineEnd + 1;
      const size_t colon = line.find(':');
      if (colon == std::string::npos) continue;
      std::string name = line.substr(0, colon);
      for (char& c : name) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
      while (!name.empty() && (name.back() == ' ' || name.back() == '\t' ||
                               name.back() == '\r'))
        name.pop_back();
      if (name == "content-length") {
        std::string value = line.substr(colon + 1);
        while (!value.empty() && value.back() == '\r') value.pop_back();  // CRLF ending
        while (!value.empty() && (value.front() == ' ' || value.front() == '\t'))
          value.erase(value.begin());
        while (!value.empty() && (value.back() == ' ' || value.back() == '\t')) value.pop_back();
        if (value.empty()) {
          malformed = true;  // empty value
        } else {
          for (const char c : value) {
            // Reject signed (+/-), non-digit and trailing-junk values.
            if (c < '0' || c > '9') malformed = true;
          }
          if (!malformed) {
            errno = 0;
            char* parseEnd = nullptr;
            const unsigned long long parsed = std::strtoull(value.c_str(), &parseEnd, 10);
            // Header+body budget: reject when end + cl would exceed the cap
            // (guarded so kMaxRequestBytes - end never underflows).
            const unsigned long long budget =
                end <= kMaxRequestBytes
                    ? static_cast<unsigned long long>(kMaxRequestBytes - end)
                    : 0;
            if (errno == ERANGE || parseEnd != value.c_str() + value.size() || parsed > budget) {
              malformed = true;  // overflow, junk, or header+body over the request cap
            } else {
              cl = static_cast<size_t>(parsed);
            }
          }
        }
        break;
      }
    }
    if (malformed) return std::string{};  // httpLoop turns the empty parse into a 400
    if (buf.size() - end >= cl) return buf;
  }
  return buf;
}

void sleepSlice(int ms) { std::this_thread::sleep_for(std::chrono::milliseconds(ms)); }

}  // namespace

DlnaSource::DlnaSource(DlnaConfig cfg, PcmPipeline& pipe, StatusFn onStatus, CoverFn onCover)
    : cfg_(std::move(cfg)),
      pipe_(pipe),
      onStatus_(std::move(onStatus)),
      onCover_(std::move(onCover)),
      uuid_(normaliseUuid(cfg_.uuid, cfg_.friendlyName)),
      listener_(this) {
  sr::dlna::RendererConfig rc;
  rc.device.uuid = uuid_;
  rc.device.friendlyName = cfg_.friendlyName;
  renderer_ = std::make_unique<sr::dlna::Renderer>(rc, &listener_);
}

DlnaSource::~DlnaSource() { stop(); }

bool DlnaSource::start() {
  if (running_.exchange(true)) return true;
  stopping_.store(false);
  workerStop_.store(false);
  soapPaused_.store(false);
  {
    const std::string detected = detectLocalIpv4(cfg_.bindAddress);
    {
      std::lock_guard<std::mutex> lk(advertiseMu_);
      advertiseIp_ = detected;
    }
    // An explicit 127.0.0.1 bindAddress is validIpv4(), so it is not treated
    // as this transient fallback (and ssdpLoop will not retry over it).
    if (!validIpv4(cfg_.bindAddress) && detected == "127.0.0.1") {
      logf("dlna: no non-loopback IPv4 address yet, advertising 127.0.0.1 "
           "(will keep retrying in the SSDP loop)");
    }
  }

  const int fd = ::socket(AF_INET, SOCK_STREAM, 0);
  if (fd < 0) {
    logf("dlna: socket failed: %s", std::strerror(errno));
    running_.store(false);
    return false;
  }
  const int one = 1;
  ::setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
  sockaddr_in a{};
  a.sin_family = AF_INET;
  a.sin_port = htons(static_cast<uint16_t>(cfg_.httpPort));
  if (validIpv4(cfg_.bindAddress)) {
    ::inet_pton(AF_INET, cfg_.bindAddress.c_str(), &a.sin_addr);
  } else {
    if (!cfg_.bindAddress.empty())
      logf("dlna: bindAddress \"%s\" is not an IPv4 address, binding any", cfg_.bindAddress.c_str());
    a.sin_addr.s_addr = htonl(INADDR_ANY);
  }
  if (::bind(fd, reinterpret_cast<sockaddr*>(&a), sizeof a) != 0) {
    logf("dlna: http bind :%d failed: %s", cfg_.httpPort, std::strerror(errno));
    ::close(fd);
    running_.store(false);
    return false;
  }
  if (::listen(fd, 16) != 0) {
    logf("dlna: http listen failed: %s", std::strerror(errno));
    ::close(fd);
    running_.store(false);
    return false;
  }
  sockaddr_in got{};
  socklen_t glen = sizeof got;
  if (::getsockname(fd, reinterpret_cast<sockaddr*>(&got), &glen) == 0)
    boundPort_.store(ntohs(got.sin_port));
  else
    boundPort_.store(cfg_.httpPort);
  listenFd_.store(fd);

  if (cfg_.enableSsdp) {
    sr::dlna::SsdpConfig sc;
    sc.uuid = uuid_;
    sc.friendlyName = cfg_.friendlyName;
    sc.descriptionUrl = "http://" + advertiseIp() + ":" + std::to_string(boundPort_.load()) +
                        "/desc.xml";
    sc.announceIntervalSec = 1800;
    ssdp_ = std::make_unique<sr::dlna::Ssdp>(sc);
  }
  try {
    httpThread_ = std::thread(&DlnaSource::httpLoop, this);
    if (cfg_.enableSsdp) ssdpThread_ = std::thread(&DlnaSource::ssdpLoop, this);
  } catch (const std::exception& e) {
    logf("dlna: failed to start server thread: %s", e.what());
    stop();
    return false;
  }
  logf("dlna: %s at http://%s:%d/desc.xml", cfg_.friendlyName.c_str(), advertiseIp().c_str(),
       boundPort_.load());
  return true;
}

void DlnaSource::stop() {
  std::lock_guard<std::mutex> stopLock(stopMu_);
  stopping_.store(true);
  workerStop_.store(true);
  artSeq_.fetch_add(1);
  {
    std::lock_guard<std::mutex> lk(fetcherMu_);
    if (activeFetcher_ != nullptr) activeFetcher_->cancel();
  }
  {
    std::lock_guard<std::mutex> lk(artFetcherMu_);
    if (artFetcher_ != nullptr) artFetcher_->cancel();
  }
  stopArt();
  stopPlayback();
  if (httpThread_.joinable()) httpThread_.join();
  // If httpThread_ never ran (e.g. thread creation threw), close listenFd_ here.
  const int leftoverFd = listenFd_.exchange(-1);
  if (leftoverFd >= 0) ::close(leftoverFd);
  if (ssdpThread_.joinable()) ssdpThread_.join();
  // A request that was mid-handle when stop() began may have spawned a late
  // worker; join those too now that the HTTP thread is gone.
  stopPlayback();
  stopArt();
  running_.store(false);
}

void DlnaSource::setActive(bool active) { active_.store(active); }

void DlnaSource::setPaused(bool p) { localPaused_.store(p); }

std::string DlnaSource::advertiseIp() const {
  {
    std::lock_guard<std::mutex> lk(advertiseMu_);
    if (!advertiseIp_.empty()) return advertiseIp_;
  }
  return detectLocalIpv4(cfg_.bindAddress);
}

DlnaStatus DlnaSource::status() const { return snapshotStatus(); }

std::vector<uint8_t> DlnaSource::cover() const {
  std::lock_guard<std::mutex> lk(mu_);
  return cover_;
}

DlnaStatus DlnaSource::snapshotStatus() const {
  std::lock_guard<std::mutex> lk(mu_);
  return status_;
}

DlnaStatus DlnaSource::applyStatus(DlnaState state, const std::string& title,
                                   const std::string& artist, const std::string& album,
                                   const std::string& artUri, uint64_t& seqOut) {
  std::lock_guard<std::mutex> lk(mu_);
  status_.state = state;
  status_.title = title;
  status_.artist = artist;
  status_.album = album;
  status_.albumArtUri = artUri;
  seqOut = ++statusSeq_;
  return status_;
}

void DlnaSource::notifyStatus(const DlnaStatus& st, uint64_t seq) {
  // Callers applyStatus() first and release mu_; deliver under cbMu_ only.
  // Suppress duplicates/out-of-order deliveries already replayed by
  // setCallbacks() (which sets deliveredStatusSeq_ to its snapshot seq).
  std::lock_guard<std::mutex> cbLock(cbMu_);
  if (seq <= deliveredStatusSeq_) return;
  deliveredStatusSeq_ = seq;
  if (!onStatus_) return;
  try {
    onStatus_(st);
  } catch (...) {
    logf("dlna: status callback threw");
  }
}

void DlnaSource::notifyCover(const std::vector<uint8_t>& rgba, uint64_t seq) {
  std::lock_guard<std::mutex> cbLock(cbMu_);
  if (seq <= deliveredCoverSeq_) return;
  deliveredCoverSeq_ = seq;
  if (!onCover_) return;
  try {
    onCover_(rgba);
  } catch (...) {
    logf("dlna: cover callback threw");
  }
}

void DlnaSource::setCallbacks(StatusFn onStatus, CoverFn onCover) {
  std::lock_guard<std::mutex> cbLock(cbMu_);
  onStatus_ = std::move(onStatus);
  onCover_ = std::move(onCover);
  DlnaStatus st;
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
  // Replayed snapshot is now delivered: in-flight notifies carrying these
  // (or older) seqs are suppressed as duplicates instead of redelivered.
  deliveredStatusSeq_ = stSeq;
  deliveredCoverSeq_ = covSeq;
  // Still holding cbMu_: no live callback can interleave with this replay.
  if (st.state != DlnaState::Idle && onStatus_) {
    try {
      onStatus_(st);
    } catch (...) {
      logf("dlna: status callback threw");
    }
  }
  if (!cov.empty() && onCover_) {
    try {
      onCover_(cov);
    } catch (...) {
      logf("dlna: cover callback threw");
    }
  }
}

void DlnaSource::Listener::onSetUri(std::string_view uri, std::string_view metadata) {
  if (self != nullptr) self->onSetUri(uri, metadata);
}
void DlnaSource::Listener::onPlay() {
  if (self != nullptr) self->onPlay();
}
void DlnaSource::Listener::onPause() {
  if (self != nullptr) self->onPause();
}
void DlnaSource::Listener::onStop() {
  if (self != nullptr) self->onStop();
}

void DlnaSource::onSetUri(std::string_view uri, std::string_view metadata) {
  stopPlayback();
  stopArt();
  const std::string url(uri);
  sr::dlna::didl::TrackMeta meta = sr::dlna::didl::parse(metadata);
  if (meta.title.empty()) meta.title = titleFromUrl(url);
  uint64_t coverSeq = 0;
  {
    std::lock_guard<std::mutex> lk(mu_);
    uri_ = url;
    didlMeta_ = meta;
    cover_.clear();  // new URI: the previous track's art no longer applies
    coverSeq = ++coverSeq_;
  }
  elapsedSec_.store(0);
  soapPaused_.store(false);
  endedGen_.store(0);
  if (renderer_ != nullptr) {
    renderer_->transport().setState(sr::dlna::avtransport::TransportState::Stopped);
    renderer_->transport().setRelTimeSeconds(0);
  }
  uint64_t statusSeq = 0;
  const DlnaStatus upd = applyStatus(DlnaState::Idle, meta.title, meta.artist, meta.album,
                                     meta.albumArtUri, statusSeq);
  logf("dlna: SetAVTransportURI \"%s\" (%s)", url.c_str(), meta.title.c_str());
  notifyStatus(upd, statusSeq);
  if (meta.albumArtUri.rfind("http://", 0) == 0) {
    startArtFetch(meta.albumArtUri);
  } else {
    notifyCover(std::vector<uint8_t>{}, coverSeq);
  }
}

void DlnaSource::onPlay() {
  const uint64_t gen = playGen_.load();
  // SOAP resume: worker still alive (paused, not ended) - just unpause it.
  if (soapPaused_.load() && gen != 0 && endedGen_.load() != gen && !workerStop_.load()) {
    soapPaused_.store(false);
    const DlnaStatus cur = snapshotStatus();
    uint64_t statusSeq = 0;
    const DlnaStatus upd = applyStatus(DlnaState::Playing, cur.title, cur.artist, cur.album,
                                       cur.albumArtUri, statusSeq);
    notifyStatus(upd, statusSeq);
    return;
  }
  std::string url;
  std::string protocolInfo;
  {
    std::lock_guard<std::mutex> lk(mu_);
    url = uri_;
    protocolInfo = didlMeta_.protocolInfo;
  }
  if (url.empty()) {
    logf("dlna: Play with no URI set, ignored");
    return;
  }
  stopPlayback();
  if (stopping_.load()) return;
  const uint64_t newGen = playGen_.fetch_add(1) + 1;
  endedGen_.store(0);
  elapsedSec_.store(0);
  soapPaused_.store(false);
  workerStop_.store(false);
  const DlnaStatus cur = snapshotStatus();
  uint64_t statusSeq = 0;
  const DlnaStatus upd = applyStatus(DlnaState::Playing, cur.title, cur.artist, cur.album,
                                     cur.albumArtUri, statusSeq);
  if (active_.load()) pipe_.requestFlush();
  notifyStatus(upd, statusSeq);
  std::lock_guard<std::mutex> lk(playbackMu_);
  try {
    playbackThread_ = std::thread(&DlnaSource::runPlayback, this, url, protocolInfo, newGen);
  } catch (const std::exception& e) {
    logf("dlna: failed to start playback worker: %s", e.what());
    workerStop_.store(true);
    endedGen_.store(newGen);
  }
}

void DlnaSource::onPause() {
  soapPaused_.store(true);
  const DlnaStatus cur = snapshotStatus();
  uint64_t statusSeq = 0;
  const DlnaStatus upd = applyStatus(DlnaState::Paused, cur.title, cur.artist, cur.album,
                                     cur.albumArtUri, statusSeq);
  notifyStatus(upd, statusSeq);
}

void DlnaSource::onStop() {
  stopPlayback();
  elapsedSec_.store(0);
  soapPaused_.store(false);
  endedGen_.store(0);
  const DlnaStatus cur = snapshotStatus();
  uint64_t statusSeq = 0;
  const DlnaStatus upd = applyStatus(DlnaState::Idle, cur.title, cur.artist, cur.album,
                                     cur.albumArtUri, statusSeq);
  if (active_.load()) pipe_.requestFlush();
  notifyStatus(upd, statusSeq);
}

void DlnaSource::stopPlayback() {
  workerStop_.store(true);
  {
    std::lock_guard<std::mutex> lk(fetcherMu_);
    if (activeFetcher_ != nullptr) activeFetcher_->cancel();
  }
  std::lock_guard<std::mutex> lk(playbackMu_);
  if (playbackThread_.joinable()) playbackThread_.join();
}

void DlnaSource::stopArt() {
  artSeq_.fetch_add(1);
  {
    std::lock_guard<std::mutex> lk(artFetcherMu_);
    if (artFetcher_ != nullptr) artFetcher_->cancel();
  }
  std::lock_guard<std::mutex> lk(artMu_);
  if (artThread_.joinable()) artThread_.join();
}

void DlnaSource::startArtFetch(std::string url) {
  // Fetch even without a cover callback: cover_ is cached for cover() replay.
  stopArt();
  const uint64_t seq = artSeq_.fetch_add(1) + 1;
  std::lock_guard<std::mutex> lk(artMu_);
  try {
    artThread_ = std::thread(&DlnaSource::runArtFetch, this, std::move(url), seq);
  } catch (const std::exception& e) {
    logf("dlna: failed to start cover worker: %s", e.what());
  }
}

void DlnaSource::runArtFetch(std::string url, uint64_t seq) {
  sr::dlna::MediaFetcher fetcher(sr::dlna::makePosixTransport());
  {
    std::lock_guard<std::mutex> lk(artFetcherMu_);
    if (seq != artSeq_.load() || stopping_.load()) return;
    artFetcher_ = &fetcher;
  }
  std::vector<uint8_t> bytes;
  bool badStatus = false;
  bool tooBig = false;
  const auto res = fetcher.fetch(
      url,
      [&](const sr::dlna::FetchStatus& st) {
        if (st.code < 200 || st.code >= 300) {
          badStatus = true;
          return false;
        }
        return seq == artSeq_.load() && !stopping_.load();
      },
      [&](const uint8_t* p, size_t n) {
        if (seq != artSeq_.load() || stopping_.load()) return false;
        if (bytes.size() + n > kMaxArtBytes) {
          tooBig = true;
          return false;
        }
        bytes.insert(bytes.end(), p, p + n);
        return true;
      });
  {
    std::lock_guard<std::mutex> lk(artFetcherMu_);
    if (artFetcher_ == &fetcher) artFetcher_ = nullptr;
  }
  if (seq != artSeq_.load() || stopping_.load()) return;
  if (tooBig) {
    logf("dlna: cover art too large, dropped");
    return;
  }
  if (badStatus || !res.ok || res.status.code < 200 || res.status.code >= 300) {
    if (!res.error.empty() && res.error != "canceled")
      logf("dlna: cover fetch failed: %s (http %d)", res.error.c_str(), res.status.code);
    return;
  }
  std::vector<uint8_t> rgba;
  std::string err;
  if (!decodeCover(bytes.data(), bytes.size(), rgba, err)) {
    logf("dlna: cover decode failed: %s", err.c_str());
    return;
  }
  if (seq != artSeq_.load() || stopping_.load()) return;
  uint64_t coverSeq = 0;
  {
    std::lock_guard<std::mutex> lk(mu_);
    if (seq != artSeq_.load() || stopping_.load()) return;
    cover_ = rgba;  // cache before notifying, for cover() replay
    coverSeq = ++coverSeq_;
  }
  notifyCover(rgba, coverSeq);
}

void DlnaSource::runPlayback(std::string url, std::string protocolInfo, uint64_t gen) {
  sr::dlna::MediaFetcher fetcher(sr::dlna::makePosixTransport());
  {
    std::lock_guard<std::mutex> lk(fetcherMu_);
    if (workerStop_.load() || stopping_.load()) return;
    activeFetcher_ = &fetcher;
  }
  std::unique_ptr<StreamingAudio> dec;
  std::unique_ptr<LinearResampler> resampler;
  uint64_t totalOutFrames = 0;
  std::vector<int16_t> pending;  // resampled 48 kHz stereo, not yet accepted by pipe_

  const auto held = [this]() {
    return soapPaused_.load() || localPaused_.load() || !active_.load();
  };
  const auto waitRunnable = [this, &held]() {
    while (!workerStop_.load() && held()) sleepSlice(20);
    return !workerStop_.load() && !stopping_.load();
  };
  // Push pending frames with backpressure. While paused/inactive we hold
  // them (the fetch is blocked inside onChunk, so the stream keeps its
  // place) instead of writing to the pipe or dropping them.
  const auto drainPending = [&]() {
    while (!pending.empty()) {
      if (workerStop_.load() || stopping_.load()) return false;
      if (held()) {
        if (!waitRunnable()) return false;
        continue;
      }
      const size_t bytes = pending.size() * sizeof(int16_t);
      const size_t took = pipe_.pushInput(reinterpret_cast<const uint8_t*>(pending.data()), bytes);
      if (took > 0) {
        size_t samples = took / sizeof(int16_t);
        if (samples > pending.size()) samples = pending.size();
        pending.erase(pending.begin(), pending.begin() + static_cast<long>(samples));
        totalOutFrames += samples / 2;
        elapsedSec_.store(static_cast<uint32_t>(totalOutFrames / kRate));
      }
      if (took < bytes) sleepSlice(5);
    }
    return !workerStop_.load() && !stopping_.load();
  };
  const auto drainDecoded = [&]() {
    if (!dec) return true;
    std::vector<int16_t> inBuf(2048 * 2);
    while (!workerStop_.load() && !stopping_.load()) {
      const size_t got = dec->read(inBuf.data(), 2048);
      if (got == 0) break;
      if (dec->rate() == 0 || dec->rate() == kRate) {
        pending.insert(pending.end(), inBuf.begin(), inBuf.begin() + static_cast<long>(got * 2));
      } else {
        if (!resampler)
          resampler = std::make_unique<LinearResampler>(dec->rate(), kRate);
        std::vector<int16_t> chunkOut;
        size_t off = 0;
        while (off < got) {
          const size_t inLeft = got - off;
          std::vector<int16_t> outBuf((inLeft * kRate / dec->rate() + 8) * 2);
          size_t used = 0;
          const size_t made = resampler->process(inBuf.data() + off * 2, inLeft, outBuf.data(),
                                                 outBuf.size() / 2, &used);
          chunkOut.insert(chunkOut.end(), outBuf.begin(),
                          outBuf.begin() + static_cast<long>(made * 2));
          if (used == 0) break;  // resampler holds the tail frame for the next call
          off += used;
        }
        pending.insert(pending.end(), chunkOut.begin(), chunkOut.end());
      }
      if (!drainPending()) return false;
      if (dec->failed()) return false;
    }
    return !workerStop_.load() && !stopping_.load();
  };

  const auto res = fetcher.fetch(
      url,
      [&](const sr::dlna::FetchStatus& st) {
        if (workerStop_.load() || stopping_.load()) return false;
        if (st.code < 200 || st.code >= 300) {
          logf("dlna: media http %d for %s", st.code, url.c_str());
          return false;
        }
        dec = std::make_unique<StreamingAudio>(st.contentTypeFull, protocolInfo);
        return true;
      },
      [&](const uint8_t* p, size_t n) {
        if (workerStop_.load() || stopping_.load()) return false;
        if (!waitRunnable()) return false;
        if (!dec) {
          logf("dlna: media chunk before headers for %s", url.c_str());
          return false;
        }
        dec->push(p, n);
        if (dec->failed()) {
          logf("dlna: decode failed for %s", url.c_str());
          return false;
        }
        return drainDecoded();
      });
  {
    std::lock_guard<std::mutex> lk(fetcherMu_);
    if (activeFetcher_ == &fetcher) activeFetcher_ = nullptr;
  }

  const bool stopped = workerStop_.load() || stopping_.load();
  const bool okStatus = res.status.code >= 200 && res.status.code < 300;
  if (!stopped && res.ok && okStatus && dec && !dec->failed()) {
    dec->finish();
    drainDecoded();
    if (dec->failed()) logf("dlna: decode failed at end of %s", url.c_str());
  } else if (!stopped) {
    if (!res.ok && res.error != "canceled")
      logf("dlna: fetch %s failed: %s (http %d)", url.c_str(), res.error.c_str(),
           res.status.code);
    else if (!okStatus && res.status.code != 0)
      logf("dlna: fetch %s http %d", url.c_str(), res.status.code);
  }
  if (!stopped) {
    endedGen_.store(gen);
    if (playGen_.load() == gen) {
      const DlnaStatus cur = snapshotStatus();
      uint64_t statusSeq = 0;
      const DlnaStatus upd = applyStatus(DlnaState::Idle, cur.title, cur.artist, cur.album,
                                         cur.albumArtUri, statusSeq);
      notifyStatus(upd, statusSeq);
    }
  }
}

void DlnaSource::httpLoop() {
  const int fd = listenFd_.load();
  if (fd < 0) return;
  while (!stopping_.load()) {
    pollfd pfd{};
    pfd.fd = fd;
    pfd.events = POLLIN;
    const int r = ::poll(&pfd, 1, 200);
    if (r < 0) {
      if (errno == EINTR) continue;
      break;
    }
    if (r == 0 || (pfd.revents & POLLIN) == 0) continue;
    const int c = ::accept(fd, nullptr, nullptr);
    if (c < 0) continue;
    timeval tv{};
    tv.tv_sec = 2;
    ::setsockopt(c, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);
    ::setsockopt(c, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof tv);
    const std::string raw = readRequest(c, stopping_);
    std::string resp;
    const auto parsed = sr::dlna::http::parseRequest(raw);
    if (!parsed) {
      resp = sr::dlna::http::buildResponse(400, "Bad Request", {}, "");
    } else if (renderer_ == nullptr) {
      resp = sr::dlna::http::internalError();
    } else {
      // Player-driven state sync (HTTP thread owns the renderer): a natural
      // EOF shows as STOPPED on the next AVTransport SOAP request. This is
      // path-gated (not action-gated) so Play after EOF is not swallowed by
      // the transport's PLAYING dedupe; non-AVTransport paths leave it alone.
      // Normalize like renderer.cpp's pathOf (RFC 7230 5.3.2): strip query
      // string and absolute-form scheme://authority prefix.
      std::string_view path = parsed->req.target;
      const size_t query = path.find('?');
      if (query != std::string_view::npos) path = path.substr(0, query);
      constexpr std::string_view kHttp = "http://";
      constexpr std::string_view kHttps = "https://";
      size_t schemeLen = 0;
      if (path.substr(0, kHttps.size()) == kHttps)
        schemeLen = kHttps.size();
      else if (path.substr(0, kHttp.size()) == kHttp)
        schemeLen = kHttp.size();
      if (schemeLen != 0) {
        const size_t slash = path.find('/', schemeLen);
        path = slash == std::string_view::npos ? std::string_view("/") : path.substr(slash);
      }
      if (path == "/AVTransport/control") {
        const uint64_t pg = playGen_.load();
        if (pg != 0 && endedGen_.load() == pg)
          renderer_->transport().setState(sr::dlna::avtransport::TransportState::Stopped);
      }
      renderer_->transport().setRelTimeSeconds(elapsedSec_.load());
      resp = renderer_->handle(parsed->req);
    }
    if (!resp.empty()) sendAll(c, resp, stopping_);
    ::close(c);
  }
  ::close(fd);
  int expected = fd;
  listenFd_.compare_exchange_strong(expected, -1);
}

void DlnaSource::ssdpLoop() {
  if (ssdp_ == nullptr) return;
  const int s = ::socket(AF_INET, SOCK_DGRAM, 0);
  if (s < 0) {
    logf("dlna: ssdp socket failed: %s (continuing without discovery)", std::strerror(errno));
    return;
  }
  const int one = 1;
  ::setsockopt(s, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
#ifdef SO_REUSEPORT
  ::setsockopt(s, SOL_SOCKET, SO_REUSEPORT, &one, sizeof one);  // best effort
#endif
  sockaddr_in a{};
  a.sin_family = AF_INET;
  a.sin_addr.s_addr = htonl(INADDR_ANY);
  a.sin_port = htons(kSsdpPort);
  if (::bind(s, reinterpret_cast<sockaddr*>(&a), sizeof a) != 0) {
    logf("dlna: ssdp bind :1900 failed: %s (continuing without discovery)",
         std::strerror(errno));
    ::close(s);
    return;
  }
  const auto applyMulticastIf = [s](const in_addr& iface) {
    if (::setsockopt(s, IPPROTO_IP, IP_MULTICAST_IF, &iface, sizeof iface) != 0)
      logf("dlna: ssdp IP_MULTICAST_IF failed: %s", std::strerror(errno));  // non-fatal
  };
  ip_mreq curMr{};
  bool haveMembership = false;
  ip_mreq mr{};
  ::inet_pton(AF_INET, kSsdpGroup, &mr.imr_multiaddr);
  in_addr iface{};
  if (::inet_pton(AF_INET, advertiseIp().c_str(), &iface) == 1) {
    mr.imr_interface = iface;
    applyMulticastIf(iface);
  } else {
    mr.imr_interface.s_addr = htonl(INADDR_ANY);
  }
  if (::setsockopt(s, IPPROTO_IP, IP_ADD_MEMBERSHIP, &mr, sizeof mr) != 0) {
    logf("dlna: ssdp IP_ADD_MEMBERSHIP failed: %s", std::strerror(errno));
  } else {
    curMr = mr;
    haveMembership = true;
  }
  const unsigned char ttl = 4;
  if (::setsockopt(s, IPPROTO_IP, IP_MULTICAST_TTL, &ttl, sizeof ttl) != 0)
    logf("dlna: ssdp IP_MULTICAST_TTL failed: %s", std::strerror(errno));  // non-fatal
  const unsigned char loop = 1;
  if (::setsockopt(s, IPPROTO_IP, IP_MULTICAST_LOOP, &loop, sizeof loop) != 0)
    logf("dlna: ssdp IP_MULTICAST_LOOP failed: %s", std::strerror(errno));  // non-fatal

  sockaddr_in mcast{};
  mcast.sin_family = AF_INET;
  mcast.sin_port = htons(kSsdpPort);
  ::inet_pton(AF_INET, kSsdpGroup, &mcast.sin_addr);
  const auto sendTo = [s](const std::vector<sr::dlna::SsdpPacket>& pkts, const sockaddr_in& to) {
    for (const auto& p : pkts)
      ::sendto(s, p.body.data(), p.body.size(), 0, reinterpret_cast<const sockaddr*>(&to),
               sizeof to);
  };

  sendTo(ssdp_->alivePackets(), mcast);
  for (int i = 0; i < 4 && !stopping_.load(); ++i) sleepSlice(50);
  if (!stopping_.load()) sendTo(ssdp_->alivePackets(), mcast);
  auto lastAlive = std::chrono::steady_clock::now();
  auto lastIpRetry = std::chrono::steady_clock::now();
  // Per-sender reply rate limit: drop an M-SEARCH from a source we answered
  // within the last 1000 ms (16-entry FIFO of recent senders).
  struct RecentReply {
    uint32_t addr = 0;  // sin_addr.s_addr (network order)
    uint16_t port = 0;  // sin_port (network order)
    std::chrono::steady_clock::time_point at{};
  };
  RecentReply recent[16];
  size_t recentNext = 0;

  while (!stopping_.load()) {
    pollfd pfd{};
    pfd.fd = s;
    pfd.events = POLLIN;
    const int r = ::poll(&pfd, 1, 200);
    if (r > 0 && (pfd.revents & POLLIN) != 0) {
      char buf[2048];
      sockaddr_in from{};
      socklen_t fl = sizeof from;
      const ssize_t n = ::recvfrom(s, buf, sizeof buf, 0, reinterpret_cast<sockaddr*>(&from), &fl);
      if (n > 0) {
        const auto now = std::chrono::steady_clock::now();
        bool recentSender = false;
        size_t slot = recentNext;
        for (size_t i = 0; i < 16; ++i) {
          if (recent[i].port != 0 && recent[i].addr == from.sin_addr.s_addr &&
              recent[i].port == from.sin_port) {
            if (now - recent[i].at < std::chrono::milliseconds(1000)) recentSender = true;
            slot = i;
            break;
          }
        }
        if (!recentSender) {
          recent[slot] = {from.sin_addr.s_addr, from.sin_port, now};
          if (slot == recentNext) recentNext = (recentNext + 1) % 16;
          int replied = 0;  // at most 16 replies per poll tick
          for (const auto& reply : ssdp_->onSearch(std::string_view(buf, static_cast<size_t>(n)))) {
            if (replied >= 16) break;
            sendTo({reply}, from);
            ++replied;
          }
        }
      }
    }
    if (std::chrono::steady_clock::now() - lastIpRetry >= std::chrono::seconds(5)) {
      lastIpRetry = std::chrono::steady_clock::now();
      // Only a transient 127.0.0.1 fallback is retried: an explicit valid
      // bindAddress (including 127.0.0.1) is never overridden.
      if (!validIpv4(cfg_.bindAddress) && advertiseIp() == "127.0.0.1") {
        const std::string detected = detectLocalIpv4("");
        if (validIpv4(detected) && detected != "127.0.0.1" && !isLoopbackIpv4(detected)) {
          in_addr newIface{};
          if (::inet_pton(AF_INET, detected.c_str(), &newIface) == 1) {
            // Join the new interface FIRST: only on success switch advertising
            // over. On failure advertiseIp_ stays 127.0.0.1 (and ssdp_ is not
            // replaced), so the retry condition above keeps firing every 5 s.
            ip_mreq newMr{};
            ::inet_pton(AF_INET, kSsdpGroup, &newMr.imr_multiaddr);
            newMr.imr_interface = newIface;
            const ip_mreq oldMr = curMr;
            const bool hadMembership = haveMembership;
            if (::setsockopt(s, IPPROTO_IP, IP_ADD_MEMBERSHIP, &newMr, sizeof newMr) != 0) {
              logf("dlna: ssdp IP_ADD_MEMBERSHIP on %s failed: %s (will retry)",
                   detected.c_str(), std::strerror(errno));
            } else {
              if (hadMembership &&
                  ::setsockopt(s, IPPROTO_IP, IP_DROP_MEMBERSHIP, &oldMr, sizeof oldMr) != 0)
                logf("dlna: ssdp IP_DROP_MEMBERSHIP failed: %s", std::strerror(errno));
              curMr = newMr;
              haveMembership = true;
              applyMulticastIf(newIface);
              {
                std::lock_guard<std::mutex> lk(advertiseMu_);
                advertiseIp_ = detected;  // also clears the 127.0.0.1 retry condition
              }
              // Rebuild SSDP on this (ssdpLoop) thread with the new URL.
              sr::dlna::SsdpConfig sc;
              sc.uuid = uuid_;
              sc.friendlyName = cfg_.friendlyName;
              sc.descriptionUrl = "http://" + detected + ":" +
                                  std::to_string(boundPort_.load()) + "/desc.xml";
              sc.announceIntervalSec = 1800;
              ssdp_ = std::make_unique<sr::dlna::Ssdp>(sc);
              logf("dlna: ssdp advertising on %s", detected.c_str());
              sendTo(ssdp_->alivePackets(), mcast);
              lastAlive = std::chrono::steady_clock::now();
            }
          }
        }
      }
    }
    if (std::chrono::steady_clock::now() - lastAlive >= std::chrono::minutes(15)) {
      sendTo(ssdp_->alivePackets(), mcast);
      lastAlive = std::chrono::steady_clock::now();
    }
  }
  sendTo(ssdp_->byebyePackets(), mcast);
  ::close(s);
}

}  // namespace sr
