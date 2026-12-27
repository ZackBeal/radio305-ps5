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
#include "net_source.hpp"

namespace sr {

namespace {

using json = nlohmann::json;
using net::dnsA;
using net::dnsAll;
using net::rnd32;
using net::sendAllBounded;
using net::tcpConnect;

// ---- minimal WebSocket client (RFC 6455): text frames, ping/pong, close ----
constexpr int kConnectTimeoutMs = 1000;  // bound tcpConnect so a stop is prompt
constexpr int kPingEveryS = 15;          // WS keepalive ping interval (idle)
constexpr int kStallAfterS = 30;         // no inbound frame / single frame / message this long: dead link
constexpr int kSlxIdWaitS = 10;          // slx.id missing this long after an upgrade: reconnect (L5-15)
constexpr int kSlxIdPollMs = 250;        // how often the wait for slx.id re-reads it
constexpr uint64_t kSlxIdCheckMs = 10000;  // periodic slx.id re-read while WebSocket frames flow
constexpr uint64_t kAudioResumedMs = 5000;  // fresh PCM this recent clears a published Stalled
constexpr uint32_t kWsSendTimeoutMs = 2000;  // one absolute deadline for a whole WS send (M6)
constexpr uint64_t kSuspendJumpMs = 15000;  // monotonic gap treated as a Rest Mode resume (M3)
constexpr uint64_t kHangRetryCooldownMs = 15000;  // retry spacing after a failed hang publish (M7)
constexpr size_t kSlxIdMaxBytes = 256;   // slx.id is a few short lines; bigger is refused
constexpr size_t kSlxCommMax = 32;       // longest accepted comm (kernel comm is 16)

const char* outcomeName(ReadOutcome o) {
  switch (o) {
    case ReadOutcome::Ok: return "ok";
    case ReadOutcome::StoppedByRequest: return "stopped";
    case ReadOutcome::WsStallTimeout: return "ws-stall";
    case ReadOutcome::PeerClosed: return "peer-closed";
    case ReadOutcome::IoError: return "io-error";
  }
  return "unknown";
}

int remainingMs(std::chrono::steady_clock::time_point deadline) {
  const auto now = std::chrono::steady_clock::now();
  if (now >= deadline) return 0;
  return int(std::chrono::duration_cast<std::chrono::milliseconds>(deadline - now).count());
}

bool wsSend(int fd, uint8_t op, const std::string& payload, const std::atomic<bool>* running) {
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
  return sendAllBounded(fd, f.data(), f.size(), kWsSendTimeoutMs, running);
}

// One bounded read of n bytes. The total frame deadline (Astra B2) is not extended by a slow
// trickle or EINTR: every header/length/mask/body read shares the same absolute deadline.
ReadOutcome readFull(int fd, uint8_t* p, size_t n, const std::atomic<bool>& running,
                     std::chrono::steady_clock::time_point frameStart,
                     std::chrono::steady_clock::time_point frameDeadline,
                     std::chrono::steady_clock::time_point& lastIn,
                     std::chrono::steady_clock::time_point& lastPing, std::mutex& wsMx,
                     const std::function<void(uint64_t)>& tick) {
  while (n) {
    if (!running) return ReadOutcome::StoppedByRequest;
    const auto now = std::chrono::steady_clock::now();
    if (now >= frameDeadline) {
      const auto total = std::chrono::duration_cast<std::chrono::milliseconds>(now - frameStart).count();
      SR_LOG(sr::LogLevel::Warn, "soloist: ws stall (frame deadline after %lld ms)",
             (long long)total);
      return ReadOutcome::WsStallTimeout;
    }
    if (now - lastIn >= std::chrono::seconds(kStallAfterS)) {
      const auto idle = std::chrono::duration_cast<std::chrono::milliseconds>(now - lastIn).count();
      SR_LOG(sr::LogLevel::Warn, "soloist: ws stall (no data for %lld ms)", (long long)idle);
      return ReadOutcome::WsStallTimeout;
    }
    if (now - lastPing >= std::chrono::seconds(kPingEveryS)) {
      bool sent = false;
      {
        std::lock_guard<std::mutex> lk(wsMx);
        sent = wsSend(fd, 9, "", &running);
      }
      if (!sent) {
        logWarn("soloist: wsSend failed (ping)");
        return ReadOutcome::IoError;
      }
      lastPing = now;
    }
    pollfd pf{fd, POLLIN, 0};
    int waitMs = 500;
    const auto deadlineMs = remainingMs(frameDeadline);
    if (deadlineMs < waitMs) waitMs = deadlineMs;
    const auto pollStart = std::chrono::steady_clock::now();
    const int pr = poll(&pf, 1, waitMs);
    const auto pollEnd = std::chrono::steady_clock::now();
    if (tick) {
      const auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(pollEnd - pollStart).count();
      const uint64_t lag = elapsed > waitMs ? uint64_t(elapsed - waitMs) : 0;
      tick(lag);
    }
    if (!running) return ReadOutcome::StoppedByRequest;
    if (pr == 0) continue;
    if (pr < 0) {
      if (errno == EINTR) continue;  // retry without extending the absolute deadlines
      return ReadOutcome::IoError;
    }
    if (!(pf.revents & POLLIN)) {
      if (pf.revents & POLLHUP) return ReadOutcome::PeerClosed;
      if (pf.revents & (POLLERR | POLLNVAL)) return ReadOutcome::IoError;
      continue;
    }
    ssize_t r = 0;
    for (;;) {
      r = recv(fd, p, n, MSG_DONTWAIT);
      if (r < 0 && errno == EINTR) {
        if (!running) return ReadOutcome::StoppedByRequest;
        if (std::chrono::steady_clock::now() >= frameDeadline) {
          const auto total =
              std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - frameStart)
                  .count();
          SR_LOG(sr::LogLevel::Warn, "soloist: ws stall (frame deadline after %lld ms)",
                 (long long)total);
          return ReadOutcome::WsStallTimeout;
        }
        continue;
      }
      break;
    }
    if (r == 0) return ReadOutcome::PeerClosed;
    if (r < 0) {
      if (errno == EAGAIN || errno == EWOULDBLOCK) continue;
      return ReadOutcome::IoError;
    }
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

// Schema probe for Soloist's frame shapes. Logs KEY NAMES only, never a value, token or title, and only
// names on the fixed allowlist below are printed. Any other key (a dynamic or identifier-shaped name,
// a username) is counted as other=N and its name is never shown. is_active is reported as presence
// only (has_is_active=0|1): its value is never logged.
constexpr const char* kSchemaKeyAllowlist[] = {
    "type",    "logged_in",    "is_active",     "active",         "active_device",
    "is_active_device", "device_name", "device_id", "device",     "state",
    "status",  "item",         "context",       "position",       "volume",
    "shuffle", "repeat",       "audio_quality", "options",        "available_actions",
    "error",   "message",      "command",       "reason",         "code",
};

bool isSchemaKeyAllowed(const std::string& k) {
  for (const char* known : kSchemaKeyAllowlist)
    if (k == known) return true;
  return false;
}

// "N [allowlisted,names] other=M": N is every key of the object, M the keys off the allowlist.
std::string keyNames(const json& o) {
  std::string listed;
  size_t other = 0;
  for (const auto& kv : o.items()) {
    if (!isSchemaKeyAllowed(kv.key())) {
      ++other;
      continue;
    }
    if (!listed.empty()) listed += ',';
    listed += kv.key();
  }
  return std::to_string(o.size()) + " [" + listed + "] other=" + std::to_string(other);
}

// `once` is the link's flag (loggedAuthKeys_ / loggedStateKeys_): the first call logs, and the flag is
// never reset, so a later call (even on a reconnect) does nothing.
void logSchemaKeysOnce(bool& once, const char* kind, const json& m, const json& st, bool sawActive) {
  if (once) return;
  once = true;
  std::string line = "keys=" + keyNames(m);
  if (&st != &m) line += " state_keys=" + keyNames(st);
  logInfo("soloist: schema %s %s has_is_active=%d", kind, line.c_str(), sawActive ? 1 : 0);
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
    if (gen != c->gen) logDbg("soloist: cover for an earlier track arrived late; dropped");
    else if (bytes.empty()) {
      logWarn("soloist: cover download failed (%s)", sr::redactUrl(url).c_str());
      sr::healthSnapshot().noteWarn(sr::Component::Covers);
    } else if (!ok) {
      logWarn("soloist: cover: %s", err.c_str());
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
    : meta_(std::move(meta)), coreStartMs_(steadyNowMs()) {
  sr::soloistVitals().backoffMs.store(static_cast<uint32_t>(kBaseBackoffMs),
                                      std::memory_order_relaxed);
  // Per-instance deterministic jitter stream (LCG state), independent for each link.
  backoffLcg_ = uint32_t(reinterpret_cast<uintptr_t>(this) >> 4) ^ uint32_t(coreStartMs_) ^
                0x9E3779B9u;
  covers_->dns = std::move(dnsServer);
  covers_->meta = meta_;
  if (!caBundle.empty() && access(caBundle.c_str(), R_OK) == 0) covers_->ca = std::move(caBundle);
  else logWarn("soloist: no CA bundle at %s: album art over plain HTTP", caBundle.c_str());
  const size_t c = wsHostPort.rfind(':');
  if (c == std::string::npos) {
    host_ = wsHostPort;
    logWarn("soloist: soloist_ws missing port, using default 9090");
  } else {
    host_ = wsHostPort.substr(0, c);
    const char* begin = wsHostPort.c_str() + c + 1;
    char* end = nullptr;
    const long p = std::strtol(begin, &end, 10);
    if (end == begin || *end != '\0' || p < 1 || p > 65535)
      logWarn("soloist: bad soloist_ws port '%s', using default 9090", begin);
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
  alive_->store(false, std::memory_order_release);
  {
    std::lock_guard<std::mutex> l(covers_->mu);  // waits for a cover being handed over right now
    covers_->alive = false;
  }
  {
    const PcmArrivalProbe* probe = pcmProbe_.exchange(nullptr, std::memory_order_acq_rel);
    if (probe) probe->setTimingHook(nullptr);  // release the hook before this object goes away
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

uint64_t SoloistLink::steadyNowMs() {
  return uint64_t(std::chrono::duration_cast<std::chrono::milliseconds>(
                      std::chrono::steady_clock::now().time_since_epoch())
                      .count());
}

uint64_t SoloistLink::nowMs() const {
  return nowMs_ ? nowMs_() : steadyNowMs();
}

// Fix D: [ms since core start] for the timing lines the startup-grace sizing is based on. A test
// clock that starts below coreStartMs_ (an arbitrary test epoch) clamps to 0 instead of wrapping.
void SoloistLink::timingLog(const char* event, uint64_t atMs) {
  const uint64_t at = atMs ? atMs : nowMs();
  logDbg("soloist: timing: %s t=%llu", event,
         (unsigned long long)(at > coreStartMs_ ? at - coreStartMs_ : 0));
}

void SoloistLink::setAudioWatch(const PcmArrivalProbe* probe, const std::atomic<bool>* spotifyMuted) {
  const PcmArrivalProbe* old = pcmProbe_.load(std::memory_order_acquire);
  if (old && old != probe) old->setTimingHook(nullptr);
  pcmProbe_.store(probe, std::memory_order_release);
  spotifyMuted_.store(spotifyMuted, std::memory_order_release);
  // Fix D + Astra m1: the timing hook captures the shared alive flag and the base clock by value,
  // so a probe worker that outlives this link never touches freed members.
  if (probe) {
    auto alive = alive_;
    const uint64_t coreStart = coreStartMs_;
    probe->setTimingHook([alive, coreStart](const char* event, uint64_t atMs) {
      if (!alive->load(std::memory_order_acquire)) return;
      const uint64_t at = atMs ? atMs : steadyNowMs();
      logDbg("soloist: timing: %s t=%llu", event,
             (unsigned long long)(at > coreStart ? at - coreStart : 0));
    });
  }
}

void SoloistLink::command(const char* name) {
  // A device that is not the active Connect target takes no transport commands. get_state is a read
  // and always allowed. This is the fast check; it is repeated under wsMx_ before the send.
  const bool isGetState = std::strcmp(name, "get_state") == 0;
  if (!deviceActive_.load(std::memory_order_acquire) && !isGetState) {
    logDbg("soloist: dropping command '%s' while device inactive", name);
    return;
  }
  auto& vitals = sr::soloistVitals();
  bool hadFd = false, sent = false, droppedInactive = false;
  uint64_t seq = 0;
  {
    std::lock_guard<std::mutex> lk(wsMx_);
    // is_active may have flipped while this thread waited for the socket lock: a transport command
    // must not go out to a device that became inactive meanwhile.
    if (!isGetState && !deviceActive_.load(std::memory_order_acquire)) {
      droppedInactive = true;
    } else {
      seq = cmdSeq_.fetch_add(1, std::memory_order_relaxed) + 1;
      vitals.cmdSent.fetch_add(1, std::memory_order_relaxed);
      vitals.lastCmdMs.store(nowMs(), std::memory_order_relaxed);
      if (fd_ >= 0) {
        hadFd = true;
        sent = wsSend(fd_, 1, std::string("{\"type\":\"command\",\"command\":\"") + name + "\"}",
                      &running_);
        if (!sent) shutdown(fd_, SHUT_RDWR);  // let run() notice the dead link and reconnect
      }
    }
  }
  if (droppedInactive) {
    logDbg("soloist: dropping command '%s' while device inactive", name);
    return;
  }
  if (!sent) {
    vitals.cmdFail.fetch_add(1, std::memory_order_relaxed);
    if (hadFd)
      logWarn("soloist: wsSend failed (command %s cmd=%llu)", name, (unsigned long long)seq);
    else
      logDbg("soloist: command %s dropped (not connected cmd=%llu)", name, (unsigned long long)seq);
    return;
  }
  logDbg("soloist: command %s cmd=%llu", name, (unsigned long long)seq);
}

// Sign-out and the inactive transition: queued covers are dropped and a running download is
// discarded on arrival (its generation no longer matches). Never held across a metadata callback.
void SoloistLink::cancelPendingCovers() {
  std::lock_guard<std::mutex> l(covers_->mu);
  ++covers_->gen;
  covers_->pending.reset();
}

// L5-12: at most one cover download runs at a time. A request that arrives meanwhile takes the
// pending slot (drop-oldest), and the running worker picks it up when its download ends, so a burst
// of skips costs one thread and one download. lastCover_ is run-thread only (handle() and here).
void SoloistLink::fetchCover(std::string url) {
  if (url.empty() || url == lastCover_) return;
  std::lock_guard<std::mutex> l(covers_->mu);
  if (!covers_->alive) return;
  if (covers_->dns.empty()) {
    if (lastCover_.empty()) logInfo("soloist: no dns= in config.txt: album art is off");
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
  static const char* const kName[] = {"connecting", "offline", "signed out", "ready", "stalled"};
  logInfo("soloist: link %s", kName[int(l)]);
  static const char* const kHealthName[] = {"connecting", "offline", "signed-out", "ready", "stalled"};
  sr::healthSnapshot().noteSoloist(kHealthName[int(l)], consecutiveStalls_.load());
  for (auto* m : meta_) m->onLink(l);
}

void SoloistLink::handle(const std::string& text) {
  json m = json::parse(text, nullptr, false);
  if (m.is_discarded() || !m.is_object()) return;
  const std::string type = m.contains("type") && m["type"].is_string() ? m["type"].get<std::string>() : "";
  // Playback fields sit under "state" in most frames; a flat frame is its own state.
  const json& st = m.contains("state") && m["state"].is_object() ? m["state"] : m;
  // is_active (Connect target). A boolean in the nested state overrides the top-level one. An absent
  // or non-boolean value changes nothing, so a partial frame keeps the last known state.
  bool sawActive = false, nextActive = false;
  if (m.contains("is_active") && m["is_active"].is_boolean()) {
    sawActive = true;
    nextActive = m["is_active"].get<bool>();
  }
  if (st.contains("is_active") && st["is_active"].is_boolean()) {
    sawActive = true;
    nextActive = st["is_active"].get<bool>();
  }
  if (type == "auth_state") logSchemaKeysOnce(loggedAuthKeys_, "auth_state", m, st, sawActive);
  if (st.contains("status") || st.contains("item"))
    logSchemaKeysOnce(loggedStateKeys_, "playback_state", m, st, sawActive);

  const bool signedOut = type == "auth_state" &&
                         !(m.contains("logged_in") && m["logged_in"].is_boolean() && m["logged_in"].get<bool>());
  if (signedOut) {
    // Explicit sign-out. It does not touch deviceActive_ (a legacy client must not be trapped inactive),
    // and it returns at once, so a trailing item or status in the same frame cannot re-authenticate.
    connAuthReady_ = false;
    epochAuthReady_ = false;  // explicit SignedOut clears the process-scoped epoch auth too
    lastWasPlaying_ = false;
    cancelPendingCovers();
    lastHangLogMs_ = 0;
    lastDiagLogMs_ = 0;
    lastSilenceDiagLogMs_ = 0;
    if (hangPublishedSilentPlaying_) {
      unlinkPublishedHangIfMatches(hangPath_.c_str());
      hangPublishedThisSession_ = false;
      hangPublishedSilentPlaying_ = false;
      hangWasSilence_ = false;
    }
    const bool had = !lastKey_.empty() || lastStatus_ == "playing" || lastStatus_ == "paused";
    lastKey_.clear();
    lastCover_.clear();
    lastStatus_.clear();
    if (had) {
      for (auto* s : meta_) s->onPlaybackState(false);
      for (auto* s : meta_) s->onNowPlaying(NowPlaying{});
    }
    setLink(SourceLink::SignedOut);
    return;
  }

  if (type == "track_changed") lastTrackChangeMs_ = nowMs();  // Issue #1: a new track's buffer-start grace starts here
  bool needGetState = false;
  const bool wasActive = deviceActive_.load(std::memory_order_relaxed);
  if (sawActive && wasActive && !nextActive) {
    deviceActive_.store(false, std::memory_order_release);
    logInfo("soloist: device inactive (not active Connect target)");
    cancelPendingCovers();
    lastHangLogMs_ = 0;
    lastDiagLogMs_ = 0;
    lastSilenceDiagLogMs_ = 0;
    // Only our silent-playing report is taken back; a ws-stall report stays for sr-launch.
    if (hangPublishedSilentPlaying_) {
      unlinkPublishedHangIfMatches(hangPath_.c_str());
      hangPublishedThisSession_ = false;
      hangPublishedSilentPlaying_ = false;
      hangWasSilence_ = false;
    }
    // Stalled is set only by the silent-playing trip in maybeDetectHang, so clearing it here is right
    // whether or not that report reached disk. SignedOut and Connecting are never touched.
    if (link_ == SourceLink::Stalled) setLink(SourceLink::Ready);
    const bool had = !lastKey_.empty() || lastStatus_ == "playing" || lastStatus_ == "paused";
    lastKey_.clear();
    lastCover_.clear();
    lastStatus_ = "idle";
    if (had) {
      for (auto* s : meta_) s->onPlaybackState(false);
      for (auto* s : meta_) s->onNowPlaying(NowPlaying{});
    }
  } else if (sawActive && !wasActive && nextActive) {
    deviceActive_.store(true, std::memory_order_release);
    lastDeviceActiveMs_ = nowMs();
    lastPlayingTransitionMs_ = lastDeviceActiveMs_;
    logInfo("soloist: device active");
    // A frame without playback state needs one get_state to show what is playing now.
    if (!(st.contains("item") && st["item"].is_object()) && !(st.contains("status") && st["status"].is_string()))
      needGetState = true;
  }
  if (type == "track_changed" && deviceActive_.load(std::memory_order_relaxed)) needGetState = true;
  if (type == "auth_state") {  // logged_in is true here: an explicit sign-out returned above
    connAuthReady_ = true;
    epochAuthReady_ = true;
    setLink(SourceLink::Ready);
    needGetState = true;
  }
  if (type == "error") {
    // The server's text, URLs and tokens are never logged: only the fixed error class (L5-11).
    logWarn("soloist: error [%s]", sr::soloistErrName(sr::SoloistErr::Server));
  }

  // Read once, after this frame's transitions: an inactive device publishes nothing below.
  const bool active = deviceActive_.load(std::memory_order_relaxed);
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
    if (!title.empty()) {
      // Any valid now-playing message proves authentication, even the same item repeated.
      connAuthReady_ = true;
      epochAuthReady_ = true;
      noteHealthy();
    }
    if (active && !title.empty() && key != lastKey_) {
      lastKey_ = key;
      lastTrackChangeMs_ = nowMs();  // Issue #1: a new item's buffer-start grace starts here
      logInfo("soloist: now playing: %s - %s", sr::redactTitle(artists, 40).c_str(),
              sr::redactTitle(title, 40).c_str());
      NowPlaying np{title, artists, album, cover, uri, 0};
      for (auto* s : meta_) s->onNowPlaying(np);
    }
    if (active && !title.empty()) fetchCover(cover);  // also when a later get_state brings the cover
  }
  if (st.contains("status") && st["status"].is_string()) {
    const std::string s = st["status"].get<std::string>();
    if (s == "playing" || s == "paused" || s == "idle") {
      // A valid status echo proves authentication even when the value did not change.
      connAuthReady_ = true;
      epochAuthReady_ = true;
      noteHealthy();
    }
    if (active && (s == "playing" || s == "paused" || s == "idle") && s != lastStatus_) {
      if (s == "playing" && lastStatus_ != "playing") {
        lastPlayingTransitionMs_ = nowMs();  // Issue #1: resume grace starts at the transition
        timingLog("status-playing");        // Fix D: feeds the grace sizing
      }
      logDbg("soloist: status %s", s.c_str());
      lastStatus_ = s;
      if (s != "playing") {  // Issue #1: a silent-playing wait restarts on the next playing state
        lastHangLogMs_ = 0;
        lastDiagLogMs_ = 0;
        lastSilenceDiagLogMs_ = 0;
      }
      for (auto* sink : meta_) sink->onPlaybackState(s == "playing");
      if (s == "idle" && !lastKey_.empty()) {  // nothing loaded any more: no stale song on the wheel
        lastKey_.clear(), lastCover_.clear();  // (the next song brings its cover again)
        for (auto* sink : meta_) sink->onNowPlaying(NowPlaying{});
      }
    }
  }
  // One get_state per frame, however many of the rules above asked for it.
  if (needGetState) {
    bool sendFailed = false;
    {
      std::lock_guard<std::mutex> lk(wsMx_);
      if (fd_ >= 0 && !wsSend(fd_, 1, "{\"type\":\"command\",\"command\":\"get_state\"}", &running_)) {
        shutdown(fd_, SHUT_RDWR);
        sendFailed = true;
      }
    }
    if (sendFailed) logWarn("soloist: wsSend failed (get_state)");
  }
}

// L5-15: slx.id is "pid=P", "comm=C", "start_sec=S", "start_usec=U" (any order; other keys ignored).
// Any problem (absent, oversized, unreadable, a missing or bad value) leaves slxId_ invalid.
void SoloistLink::readSlxId(const char* path) {
  if (slxIdPath_ != path) slxIdPath_ = path;  // remember it: afterFrameWatch re-reads this target
  slxId_ = SlxId{};  // invalid until a complete, well-formed file has been read
  // O_NOFOLLOW: a symlink in /data/soloist is never deliberate. S_ISREG below rejects
  // a device or directory inode substituted in its place. O_NONBLOCK keeps a FIFO or
  // device stand-in from blocking the read (M9).
  const int fd = ::open(path, O_RDONLY | O_NONBLOCK | O_NOFOLLOW | O_CLOEXEC);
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
  const bool hadIdentity = slxSeen_;
  const bool newProcess = hadIdentity && (seenSlxPid_ != id.pid || seenSlxSec_ != id.start_sec ||
                                          seenSlxUsec_ != id.start_usec);
  slxSeen_ = true;
  seenSlxPid_ = id.pid;
  seenSlxSec_ = id.start_sec;
  seenSlxUsec_ = id.start_usec;
  slxId_ = id;
  if (!hadIdentity || newProcess) {
    // Astra B1: a first identity or a restarted Soloist starts a fresh process epoch. All
    // per-process detection/backoff/hang state is reset; NetSource's lifetime timestamps are
    // producer-owned and never cleared here (comparisons against epochStartMs_ scope them).
    epochStartMs_ = nowMs();
    epochFirstConnectMs_ = 0;
    if (wsUp_) epochFirstConnectMs_ = connectedAtMs_ ? connectedAtMs_ : epochStartMs_;
    hadAnyFrameEver_.store(false, std::memory_order_relaxed);
    consecutiveStalls_ = 0;
    connAuthReady_ = false;
    epochAuthReady_ = false;
    lastAuthReady_ = false;
    lastWasPlaying_ = false;
    lastPcmSeenMs_ = 0;
    restResumeMs_ = 0;
    lastMonotonicTickMs_ = epochStartMs_;
    clearHangPublishedState();  // also clears hangPublishedSilentPlaying_
    lastDeviceActiveMs_ = 0;    // a new process starts its PCM/silence clocks afresh
    lastHangLogMs_ = 0;
    lastDiagLogMs_ = 0;
    lastSilenceDiagLogMs_ = 0;
    lastSlxChangeMs_ = epochStartMs_;
    if (newProcess) {
      logInfo("soloist: slx.id changed (pid %d): supervision re-armed", id.pid);
      timingLog("slx-pid");  // Fix D
    }
  }
}

void SoloistLink::clearHangPublishedState() {
  hangPublishedThisSession_ = false;
  hangPublishedSilentPlaying_ = false;
  hangWasSilence_ = false;
  lastHangPublishMs_ = 0;
  lastHangAttemptMs_ = 0;
  hangPublishCountThisSession_ = 0;
  lastPublishedHangId_.clear();
}

void SoloistLink::buildVitalsSummary(char* out, size_t cap) const {
  const auto& v = sr::soloistVitals();
  std::snprintf(out, cap,
                "pcm=%llu active=%llu ws=%llu lag=%llu reconnects=%llu stalls=%llu connect_fails=%llu "
                "backoff=%llu pcmq=%llu/%llu drops=%llu cmd=%llu/%llu last_cmd=%llu flush=%llu "
                "flush_pcm=%llu hang=%llu",
                (unsigned long long)v.lastPcmMs.load(std::memory_order_relaxed),
                (unsigned long long)v.lastActiveAudioMs.load(std::memory_order_relaxed),
                (unsigned long long)v.lastWsRxMs.load(std::memory_order_relaxed),
                (unsigned long long)v.wsPollLagMaxMs.load(std::memory_order_relaxed),
                (unsigned long long)v.wsReconnects.load(std::memory_order_relaxed),
                (unsigned long long)v.wsStallsTotal.load(std::memory_order_relaxed),
                (unsigned long long)v.connectFails.load(std::memory_order_relaxed),
                (unsigned long long)v.backoffMs.load(std::memory_order_relaxed),
                (unsigned long long)v.pcmQDepth.load(std::memory_order_relaxed),
                (unsigned long long)v.pcmQMax.load(std::memory_order_relaxed),
                (unsigned long long)v.pcmDropsTotal.load(std::memory_order_relaxed),
                (unsigned long long)v.cmdSent.load(std::memory_order_relaxed),
                (unsigned long long)v.cmdFail.load(std::memory_order_relaxed),
                (unsigned long long)v.lastCmdMs.load(std::memory_order_relaxed),
                (unsigned long long)v.flushEpoch.load(std::memory_order_relaxed),
                (unsigned long long)v.lastFlushToPcmMs.load(std::memory_order_relaxed),
                (unsigned long long)v.lastHangSeq.load(std::memory_order_relaxed));
}

// Hang file for sr-launch (L5-2): the identity of the Soloist it watches, so it can tell a stale
// file from a live one. Refuses without a valid slx.id; never called from a test with the real path.
// Astra B3: includes hang_id=<pid>-<seq> and reason=; sr::requestIncidentDump runs async before
// the write. Publication state is updated ONLY when the write succeeds.
bool SoloistLink::publishHangFile(const char* path, const char* reason) {
  if (!slxId_.valid) {
    SR_LOGT(sr::LogLevel::Warn, 60000, "soloist: cannot publish hang file: slx.id invalid");
    return false;
  }
  const uint64_t now = nowMs();
  // Astra M7: a failed publish retries at most once per 15 s cooldown, so a persistent write
  // error does not bump hangSeq_ or warn on every WebSocket frame.
  if (lastHangAttemptMs_ != 0 && now >= lastHangAttemptMs_ &&
      now - lastHangAttemptMs_ < kHangRetryCooldownMs)
    return false;
  lastHangAttemptMs_ = now;
  const uint64_t seq = ++hangSeq_;
  const std::string hangId = std::to_string(int(::getpid())) + "-" + std::to_string(seq);
  char buf[256];
  const int n = std::snprintf(buf, sizeof buf,
                              "writer=radio305-core pid=%d\n"
                              "slx_pid=%d slx_comm=%s\n"
                              "slx_start_sec=%lld slx_start_usec=%lld\n"
                              "reason=%s\n"
                              "hang_id=%s\n",
                              int(::getpid()), slxId_.pid, slxId_.comm.c_str(), slxId_.start_sec,
                              slxId_.start_usec, reason, hangId.c_str());
  if (n < 0 || size_t(n) >= sizeof buf) {
    SR_LOGT(sr::LogLevel::Warn, 15000, "soloist: hang file text too long; not published");
    return false;
  }
  char vitals[256];
  buildVitalsSummary(vitals, sizeof vitals);
  sr::requestIncidentDump(reason, hangId.c_str(), vitals);
  std::string err;
  if (!sr::atomic_file::write(std::string(path), std::string(buf, size_t(n)), &err)) {
    SR_LOGT(sr::LogLevel::Warn, 15000, "soloist: hang-file write failed: %s", err.c_str());
    return false;
  }
  sr::soloistVitals().lastHangSeq.store(static_cast<uint32_t>(seq), std::memory_order_relaxed);
  hangPublishedThisSession_ = true;
  // Only our silent-playing report is taken back on inactive or sign-out. A ws-stall report written
  // here (including a later re-publish over a silent one) must never be unlinked by SoloistLink.
  hangPublishedSilentPlaying_ = std::strcmp(reason, "silent-playing") == 0;
  lastHangPublishMs_ = now;
  ++hangPublishCountThisSession_;
  lastPublishedHangId_ = hangId;
  logInfo("soloist: hang published reason=%s hang_id=%s", reason, hangId.c_str());
  return true;
}

// Best-effort unlink after recovery: only remove a file that still names our hang_id, so a newer
// report (or another writer) is never destroyed.
bool SoloistLink::unlinkPublishedHangIfMatches(const char* path) {
  if (lastPublishedHangId_.empty()) return false;
  const int fd = ::open(path, O_RDONLY | O_NONBLOCK | O_NOFOLLOW | O_CLOEXEC);
  if (fd < 0) return false;
  struct stat st {};
  if (::fstat(fd, &st) != 0 || !S_ISREG(st.st_mode)) {
    ::close(fd);
    return false;
  }
  char buf[512];
  size_t n = 0;
  bool ioError = false;
  while (n < sizeof buf - 1) {
    const ssize_t r = ::read(fd, buf + n, sizeof buf - 1 - n);
    if (r == 0) break;
    if (r < 0) {
      if (errno == EINTR) continue;
      ioError = true;
      break;
    }
    n += size_t(r);
  }
  ::close(fd);
  if (ioError || n == 0) return false;
  buf[n] = '\0';
  const std::string content(buf, n);
  const std::string needle = "hang_id=" + lastPublishedHangId_;
  const size_t pos = content.find(needle);
  if (pos == std::string::npos) return false;
  if (pos > 0 && content[pos - 1] != ' ' && content[pos - 1] != '\n' &&
      content[pos - 1] != '\r' && content[pos - 1] != '\t')
    return false;
  const size_t end = pos + needle.size();
  if (end < content.size() && content[end] != ' ' && content[end] != '\n' &&
      content[end] != '\r' && content[end] != '\t')
    return false;
  if (::unlink(path) != 0) {
    SR_LOGT(sr::LogLevel::Warn, 60000, "soloist: could not unlink recovered hang file");
    return false;
  }
  return true;
}

// L5-2 escalation: the stall streak counts across reconnects (a complete frame resets it), so three
// silent connections in a row trigger it, provided Soloist has answered at least once in this run.
bool SoloistLink::shouldEscalate(unsigned stalls, bool hadAnyFrameEver, bool alreadyPublishedThisSession) {
  return stalls >= kEscalateStalls && hadAnyFrameEver && !alreadyPublishedThisSession;
}

// `hangPublishedThisSession_` is scoped to the slx process on purpose: once a hang file was
// published, further publishes would overwrite evidence sr-launch is trying to consume, so
// reconnects do NOT clear it. Only readSlxId() re-arms it when slx.id names a new slx process.
void SoloistLink::startConnection() {
  // A fresh socket must authenticate again; never optimistically treat connect as authenticated.
  connAuthReady_ = false;
  // A fresh socket starts active; the first frame (get_state reply) states the real is_active.
  // Reconnecting while inactive anchors the PCM and silence clocks at now. An active reconnect (a
  // flap) leaves an existing anchor untouched: it neither erases nor extends the grace.
  const bool wasInactive = !deviceActive_.load(std::memory_order_relaxed);
  deviceActive_.store(true, std::memory_order_release);
  if (wasInactive) lastDeviceActiveMs_ = nowMs();
  wsUp_ = true;
  if (slxId_.valid && epochFirstConnectMs_ == 0) epochFirstConnectMs_ = nowMs();
  if (wsEverConnected_)
    sr::soloistVitals().wsReconnects.fetch_add(1, std::memory_order_relaxed);
  else
    wsEverConnected_ = true;
}

int SoloistLink::nextBackoffDelayMs() {
  const int base = backoffMs_.load(std::memory_order_relaxed);
  const int span = base / 5;  // +/-20%
  if (span <= 0) return base > 0 ? base : 1;
  backoffLcg_ = backoffLcg_ * 1664525u + 1013904223u;
  const int delta = int(backoffLcg_ % uint32_t(2 * span + 1)) - span;
  const int out = base + delta;
  return out > 0 ? out : 1;
}

void SoloistLink::noteHealthy() {
  int cur = backoffMs_.load(std::memory_order_relaxed);
  if (cur == kBaseBackoffMs) return;
  if (backoffMs_.compare_exchange_strong(cur, kBaseBackoffMs, std::memory_order_relaxed))
    sr::soloistVitals().backoffMs.store(static_cast<uint32_t>(kBaseBackoffMs), std::memory_order_relaxed);
}

bool SoloistLink::recordDisconnect(ReadOutcome outcome) {
  if (outcome != ReadOutcome::WsStallTimeout) {
    consecutiveStalls_ = 0;
    return false;
  }
  sr::soloistVitals().wsStallsTotal.fetch_add(1, std::memory_order_relaxed);
  const unsigned stalls = ++consecutiveStalls_;
  // Astra B1: the process-scoped epoch auth, not the per-connection auth cleared by
  // startConnection(), so silent reconnects after an authenticated start still escalate.
  lastAuthReady_ = epochAuthReady_;
  const bool hadFrame = hadAnyFrameEver_.load(std::memory_order_relaxed);
  if (!slxId_.valid || !hadFrame || !lastAuthReady_ || stalls < kEscalateStalls) return false;
  if (!hangPublishedThisSession_) {
    if (!shouldEscalate(stalls, hadFrame, false)) return false;
    logWarn("soloist: %u stalls in a row after Soloist had answered; publishing hang file (playing=%d)",
            stalls, lastWasPlaying_ ? 1 : 0);
    return true;
  }
  // Bounded re-publish while the SAME slx process remains wedged (Astra B3): up to 3 times per
  // PID, separated by kHangRepublishCooldownMs. A failed publish never sets
  // hangPublishedThisSession_, so retries are not locked out.
  if (hangPublishCountThisSession_ >= kMaxHangPublishesPerSession) return false;
  const uint64_t now = nowMs();
  if (lastHangPublishMs_ != 0 && now < lastHangPublishMs_ + kHangRepublishCooldownMs) return false;
  logWarn("soloist: still stalled after %u stalls; republishing hang file (count=%u)",
          stalls, hangPublishCountThisSession_);
  return true;
}

// Issue #1 silent-but-alive hang detection: Soloist can keep its WebSocket alive (a playing frame
// every 10 s, so the WS-stall counter never trips) while its audio pipeline stops sending PCM.
// When status is playing and no PCM has arrived for kHangThresholdMs, publish the hang file
// (sr-launch SIGKILLs and restarts slx) and show Stalled on the wheel. Gates keep a healthy but
// quiet Soloist safe: the Spotify input must be the tuned, unmuted one (another input's playback,
// or silent idle, mutes NetSource), and a return to playing (resume after pause) or an unmute
// (input switch back) gets a grace window before silence counts.
// Astra B1 process epochs:
//   - arrival grace anchors to max(epochStartMs_, epochFirstConnectMs_, lastAccept this epoch),
//     never to connectedAtMs_ (WS flapping cannot keep extending it). Cold-start processes that
//     never produce PCM work too: epoch duration substitutes for the missing PCM clock.
//   - silence detection only enables once THIS epoch established audio (lastAccept or
//     lastActiveAudioMs after epochStartMs_) and its grace anchors to max(epochStartMs_,
//     lastAccept, lastActiveAudioMs), never connectedAtMs_.
// Astra M3 + Opus Major #2: on a monotonic jump over kSuspendJumpMs (Rest Mode resume),
// noteMonotonicTick() re-baselines epochFirstConnectMs_, lastPlayingTransitionMs_ and restResumeMs_
// (the arrival/silence anchor) so a healthy Soloist is not killed on pre-suspend clocks.
void SoloistLink::noteMonotonicTick(uint64_t now) {
  if (lastMonotonicTickMs_ != 0 && now > lastMonotonicTickMs_ &&
      now - lastMonotonicTickMs_ > kSuspendJumpMs) {
    const uint64_t jump = now - lastMonotonicTickMs_;
    epochFirstConnectMs_ = now;
    lastPlayingTransitionMs_ = now;
    restResumeMs_ = now;
    logInfo("soloist: monotonic jump %llu ms (suspend resume); grace re-armed",
            (unsigned long long)jump);
  }
  lastMonotonicTickMs_ = now;
}

// Bounded re-publish while the same slx process stays wedged (up to 3, 75 s apart).
void SoloistLink::maybeDetectHang() {
  constexpr uint64_t kHangThresholdMs = 35000;   // 35 s of no PCM while claiming to play
  // Peak/audio-active secondary signal: a wedged Soloist keeps writing valid but zero-filled PCM
  // frames, so lastPcmArrivalMs() stays fresh. Judged separately against lastActiveAudioMs()
  // (post-gain peak or AUDIO_SIGNAL pre-gain/phone-mute evidence) with its own cold-start grace.
  constexpr uint64_t kSilenceHangThresholdMs = 60000;
  constexpr uint64_t kStartupGraceMs = 60000;
  constexpr uint64_t kResumeGraceMs = 10000;     // after a return to playing or an unmute
  constexpr uint64_t kTrackChangeGraceMs = 5000; // a new track buffers before its first PCM
  constexpr uint64_t kDiagEveryMs = 30000;       // "no PCM yet" diagnostic line rate limit
  constexpr uint64_t kDiagAfterMs = 15000;       // diagnostic starts this long after the last PCM
  constexpr uint64_t kSilenceDiagAfterMs = 30000;  // silent-PCM diagnostic starts after 30 s of silence
  constexpr uint64_t kTripLogEveryMs = 5000;     // trip log rate limit
  constexpr uint64_t kNeverMs = ~uint64_t(0);    // a transition timestamp that never happened

  const uint64_t now = nowMs();
  noteMonotonicTick(now);  // Astra M3: a Rest Mode jump re-baselines before the hang decision
  // An inactive device is not the audio we watch: its silence is not a hang (monotonic tracking above
  // keeps running, so a later reactivation still sees the true gap).
  if (!deviceActive_.load(std::memory_order_acquire)) return;
  if (lastStatus_ != "playing") return;
  const PcmArrivalProbe* probe = pcmProbe_.load(std::memory_order_acquire);
  if (!probe) return;
  const std::atomic<bool>* muted = spotifyMuted_.load(std::memory_order_acquire);
  if (!muted || muted->load(std::memory_order_acquire)) return;  // Spotify is not the tuned input
  if (!slxId_.valid) return;  // nothing to name in the hang file

  if (hangPublishedThisSession_) {
    if (hangPublishCountThisSession_ >= kMaxHangPublishesPerSession) return;
    if (lastHangPublishMs_ != 0 && now < lastHangPublishMs_ + kHangRepublishCooldownMs) return;
    // Fall through only to re-validate that the same process is still wedged.
  }
  const uint64_t lastPcm = probe->lastPcmArrivalMs();
  const uint64_t lastAccept = probe->lastBridgeAcceptMs();
  const uint64_t lastActive = probe->lastActiveAudioMs();
  const uint64_t sinceTrackChange = now > lastTrackChangeMs_ ? now - lastTrackChangeMs_ : 0;
  const uint64_t sinceResume = lastPlayingTransitionMs_ == 0   ? kNeverMs
                               : now > lastPlayingTransitionMs_ ? now - lastPlayingTransitionMs_
                                                                : 0;
  const uint64_t sinceUnmute = lastUnmuteMs_ == 0   ? kNeverMs
                               : now > lastUnmuteMs_ ? now - lastUnmuteMs_
                                                     : 0;

  // Resume, unmute and track-change graces, shared by the trip and both diagnostics below.
  const bool gracesPassed = sinceResume >= kResumeGraceMs && sinceUnmute >= kResumeGraceMs &&
                            sinceTrackChange >= kTrackChangeGraceMs;
  const auto addCap = [](uint64_t base, uint64_t add) {
    return base > kNeverMs - add ? kNeverMs : base + add;
  };
  // Arrival grace anchor (Astra B1): epoch start, first connect of this identity (once, not per
  // flap), a Rest Mode resume, and a bridge accept only if it happened in this epoch. No
  // connectedAtMs_ anchor.
  uint64_t arrivalAnchor = std::max(epochStartMs_, epochFirstConnectMs_);
  if (restResumeMs_ > arrivalAnchor) arrivalAnchor = restResumeMs_;
  if (lastAccept > epochStartMs_) arrivalAnchor = std::max(arrivalAnchor, lastAccept);
  const uint64_t arrivalGraceEnd = addCap(arrivalAnchor, kStartupGraceMs);
  const bool pastStartupGrace = now > arrivalGraceEnd;
  // PCM belongs to this epoch only when it is newer than epochStartMs_; a Rest Mode resume
  // re-baselines the anchor so pre-suspend PCM is not measured as fresh silence. A cold-start
  // process that never produced PCM measures its silence from the epoch start, not from 0.
  const uint64_t pcmAnchor = lastPcm > epochStartMs_ ? lastPcm : epochStartMs_;
  // A reactivation (lastDeviceActiveMs_) is a lower bound too: the PCM clock starts afresh there.
  const uint64_t pcmSince = std::max(pcmAnchor > restResumeMs_ ? pcmAnchor : restResumeMs_, lastDeviceActiveMs_);
  const uint64_t sinceLastPcm = now > pcmSince ? now - pcmSince : 0;

  // Silence (peak/audio-active) detection needs THIS epoch to have established audio. Its grace
  // is anchored to max(epochStartMs_, lastAccept, lastActiveAudioMs, Rest Mode resume), never
  // connectedAtMs_, so WS reconnect flaps cannot hold it off forever.
  const bool silenceEnabled =
      lastAccept > epochStartMs_ || lastActive > epochStartMs_;
  uint64_t silenceAnchor = epochStartMs_;
  if (lastAccept > silenceAnchor) silenceAnchor = lastAccept;
  if (lastActive > silenceAnchor) silenceAnchor = lastActive;
  if (restResumeMs_ > silenceAnchor) silenceAnchor = restResumeMs_;
  const uint64_t silenceGraceEnd = addCap(silenceAnchor, kSilenceHangThresholdMs);
  const bool pastSilenceGrace = now > silenceGraceEnd;
  uint64_t activeAnchor =
      lastActive > epochStartMs_ ? lastActive : silenceAnchor;
  if (restResumeMs_ > activeAnchor) activeAnchor = restResumeMs_;
  if (lastDeviceActiveMs_ > activeAnchor) activeAnchor = lastDeviceActiveMs_;  // reactivation restarts it
  const uint64_t sinceLastActive = now > activeAnchor ? now - activeAnchor : 0;

  // Diagnostic (Issue #1 field reports): shows whether a healthy Soloist pauses its PCM
  // between tracks (log fires and then recovers) or stalls outright (log fires until trip).
  if (gracesPassed && pastStartupGrace && sinceLastPcm >= kDiagAfterMs &&
      (lastDiagLogMs_ == 0 || now - lastDiagLogMs_ >= kDiagEveryMs)) {
    logDbg("soloist: diag: status=playing, no PCM for %llu ms (hang detect threshold %llu ms)",
           (unsigned long long)sinceLastPcm, (unsigned long long)kHangThresholdMs);
    lastDiagLogMs_ = now;
  }
  // Second diagnostic for the silent-PCM wedge: zero-filled frames are arriving, so the arrival
  // line stays quiet while the peak/audio-active clock runs down.
  if (gracesPassed && silenceEnabled && pastSilenceGrace && sinceLastActive >= kSilenceDiagAfterMs &&
      (lastSilenceDiagLogMs_ == 0 || now - lastSilenceDiagLogMs_ >= kDiagEveryMs)) {
    logDbg("soloist: diag: status=playing, silence for %llu ms (silence hang threshold %u ms)",
           (unsigned long long)sinceLastActive, unsigned(kSilenceHangThresholdMs));
    lastSilenceDiagLogMs_ = now;
  }

  // Two independent triggers, OR'd: no PCM arriving at all (arrival-based, including cold-start
  // processes that never produce PCM) or PCM arriving but peak/audio-active silent for too long.
  const bool arrivalDue = pastStartupGrace && gracesPassed && sinceLastPcm >= kHangThresholdMs;
  const bool silenceDue = silenceEnabled && pastSilenceGrace && gracesPassed &&
                          sinceLastActive >= kSilenceHangThresholdMs;
  if (!arrivalDue && !silenceDue) return;

  if (lastHangLogMs_ == 0 || now - lastHangLogMs_ >= kTripLogEveryMs) {
    if (arrivalDue)
      logInfo("soloist: status=playing but no PCM for %llu ms; publishing hang report",
              (unsigned long long)sinceLastPcm);
    else
      logInfo("soloist: status=playing but silent PCM for %llu ms; publishing hang report",
              (unsigned long long)sinceLastActive);
    lastHangLogMs_ = now;
  }
  sr::healthSnapshot().noteWarn(sr::Component::Soloist);
  setLink(SourceLink::Stalled);
  hangWasSilence_ = silenceDue && !arrivalDue;
  // publishHangFile sets hangPublishedThisSession_ / lastHangPublishMs_ / hangPublishCountThisSession_
  // and hangPublishedSilentPlaying_ only on success, so a failed write is retried on the next frame.
  publishHangFile(hangPath_.c_str(), "silent-playing");
}

void SoloistLink::noteMuteEdge() {
  const std::atomic<bool>* muted = spotifyMuted_.load(std::memory_order_acquire);
  const bool nowMuted = !muted || muted->load(std::memory_order_acquire);
  if (wasMuted_ && !nowMuted) lastUnmuteMs_ = nowMs();  // input switched back to Spotify
  wasMuted_ = nowMuted;
}

void SoloistLink::afterFrameWatch() {
  noteMuteEdge();
  const uint64_t now = nowMs();
  // Bug B + Fix B: a restarted slx that never dropped our WebSocket (or a pid reused by the
  // launcher) is only visible in slx.id. Re-read the file BEFORE the hang evaluation, so the new
  // identity has already started a fresh epoch when this frame's state is judged.
  if (now - lastSlxIdCheckMs_ > kSlxIdCheckMs) {
    lastSlxIdCheckMs_ = now;
    readSlxId(slxIdPath_.c_str());
  }
  // PCM seen this epoch is evidence of a healthy connection: reset reconnect backoff.
  {
    const PcmArrivalProbe* probe = pcmProbe_.load(std::memory_order_acquire);
    if (probe) {
      const uint64_t lastPcm = probe->lastPcmArrivalMs();
      if (lastPcm != 0 && lastPcm > epochStartMs_ && lastPcm > lastPcmSeenMs_) {
        lastPcmSeenMs_ = lastPcm;
        noteHealthy();
      }
    }
  }
  maybeDetectHang();  // only after the just-received frame's state has been applied
  // A published Stalled must not stick forever when Soloist recovers on its own (or sr-launch
  // restarts it without dropping the WebSocket): fresh PCM clears the link back to Ready and, if
  // we published a hang report, unlinks it only when it still carries our hang_id (Astra B3).
  // Only while status is playing: fresh PCM around a pause transition must not show Ready over a
  // paused stream (Stalled then clears on a later PCM-with-playing, or an auth/connect change).
  if ((hangPublishedThisSession_ || link_ == SourceLink::Stalled) && lastStatus_ == "playing") {
    const PcmArrivalProbe* probe = pcmProbe_.load(std::memory_order_acquire);
    if (probe) {
      const uint64_t lastPcm = probe->lastPcmArrivalMs();
      // A silence trip must not clear on the zero-filled frames that caused it: only
      // peak/audio-active audio does. An arrival trip keeps its rule (any fresh valid PCM).
      const uint64_t resumedAt = hangWasSilence_ ? probe->lastActiveAudioMs() : lastPcm;
      if (resumedAt != 0 && now >= resumedAt && now - resumedAt <= kAudioResumedMs) {
        logInfo("soloist: audio resumed; link back to Ready");
        setLink(SourceLink::Ready);
        if (hangPublishedThisSession_) {
          const bool unlinked = unlinkPublishedHangIfMatches(hangPath_.c_str());
          logInfo("soloist: hang cleared after audio recovery%s", unlinked ? " (hang file removed)" : "");
          hangPublishedThisSession_ = false;
          hangPublishedSilentPlaying_ = false;
          hangWasSilence_ = false;
          lastPublishedHangId_.clear();
          hangPublishCountThisSession_ = 0;
          lastHangPublishMs_ = 0;
          lastHangAttemptMs_ = 0;
        }
      }
    }
  }
  updateVitals();
  // Fix D: bridge-accept and pcm-first timing lines are emitted by the probe's event-site hook
  // (installed in setAudioWatch), not sampled here: they can precede the WebSocket handshake.
}

void SoloistLink::updateVitals() {
  auto& v = sr::soloistVitals();
  v.lastWsRxMs.store(lastWsRxMs_, std::memory_order_relaxed);
  v.backoffMs.store(static_cast<uint32_t>(backoffMs_.load(std::memory_order_relaxed)), std::memory_order_relaxed);
  const PcmArrivalProbe* probe = pcmProbe_.load(std::memory_order_acquire);
  if (probe) {
    v.lastPcmMs.store(probe->lastPcmArrivalMs(), std::memory_order_relaxed);
    v.lastActiveAudioMs.store(probe->lastActiveAudioMs(), std::memory_order_relaxed);
  }
}

// Called from readFull's poll tick (WS loop) every ~500 ms: tracks poll lag, resets backoff after
// kHealthyConnectedMs of sustained connection, and emits a 5 s sr::recordRingVitals line.
void SoloistLink::onReadTick(uint64_t pollLagMs) {
  auto& v = sr::soloistVitals();
  if (pollLagMs > 0) {
    uint64_t cur = v.wsPollLagMaxMs.load(std::memory_order_relaxed);
    while (pollLagMs > cur &&
           !v.wsPollLagMaxMs.compare_exchange_weak(cur, pollLagMs, std::memory_order_relaxed)) {
    }
  }
  const uint64_t now = nowMs();
  noteMonotonicTick(now);
  const uint64_t conn = connectedAtMs_;
  if (conn != 0 && now >= conn && now - conn >= kHealthyConnectedMs) noteHealthy();
  updateVitals();
  if (lastRingVitalsMs_ != 0 && now >= lastRingVitalsMs_ && now - lastRingVitalsMs_ < 5000) return;
  lastRingVitalsMs_ = now;
  char line[512];
  std::snprintf(line, sizeof line,
                "soloist pcm=%llu active=%llu ws=%llu lag=%llu reconnects=%llu stalls=%llu "
                "connect_fails=%llu backoff=%llu pcmq=%llu/%llu drops=%llu cmd=%llu/%llu "
                "last_cmd=%llu flush=%llu flush_pcm=%llu hang=%llu",
                (unsigned long long)v.lastPcmMs.load(std::memory_order_relaxed),
                (unsigned long long)v.lastActiveAudioMs.load(std::memory_order_relaxed),
                (unsigned long long)v.lastWsRxMs.load(std::memory_order_relaxed),
                (unsigned long long)v.wsPollLagMaxMs.load(std::memory_order_relaxed),
                (unsigned long long)v.wsReconnects.load(std::memory_order_relaxed),
                (unsigned long long)v.wsStallsTotal.load(std::memory_order_relaxed),
                (unsigned long long)v.connectFails.load(std::memory_order_relaxed),
                (unsigned long long)v.backoffMs.load(std::memory_order_relaxed),
                (unsigned long long)v.pcmQDepth.load(std::memory_order_relaxed),
                (unsigned long long)v.pcmQMax.load(std::memory_order_relaxed),
                (unsigned long long)v.pcmDropsTotal.load(std::memory_order_relaxed),
                (unsigned long long)v.cmdSent.load(std::memory_order_relaxed),
                (unsigned long long)v.cmdFail.load(std::memory_order_relaxed),
                (unsigned long long)v.lastCmdMs.load(std::memory_order_relaxed),
                (unsigned long long)v.flushEpoch.load(std::memory_order_relaxed),
                (unsigned long long)v.lastFlushToPcmMs.load(std::memory_order_relaxed),
                (unsigned long long)v.lastHangSeq.load(std::memory_order_relaxed));
  sr::recordRingVitals(line);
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
  auto backoffGrow = [&] {
    int cur = backoffMs_.load(std::memory_order_relaxed);
    for (;;) {
      const int next = std::min(cur * 2, kMaxBackoffMs);
      if (backoffMs_.compare_exchange_weak(cur, next, std::memory_order_relaxed)) {
        sr::soloistVitals().backoffMs.store(static_cast<uint32_t>(next), std::memory_order_relaxed);
        break;
      }
    }
  };
  auto backoffWaitAndGrow = [&] {
    const int delay = nextBackoffDelayMs();
    waitStop(delay);
    backoffGrow();
  };
  while (running_) {
    in_addr ip{};
    inet_pton(AF_INET, host_.c_str(), &ip);
    // One deadline shared with tcpConnect: it polls at most this long, so a stop is prompt.
    const auto connectDeadline =
        std::chrono::steady_clock::now() + std::chrono::milliseconds(kConnectTimeoutMs);
    const int fd = tcpConnect(ip.s_addr, port_, remainingMs(connectDeadline));
    if (fd < 0) {
      sr::soloistVitals().connectFails.fetch_add(1, std::memory_order_relaxed);
      if (lastFail != 1)
        logWarn("soloist: cannot connect to %s:%u (errno %d); retrying backoff=%d ms",
                host_.c_str(), port_, errno, backoffMs_.load(std::memory_order_relaxed));
      lastFail = 1;
      down();
      backoffWaitAndGrow();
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
      k += i + 2 < 16 ? b64[(v & 63)] : '=';
    }
    const std::string hs = "GET / HTTP/1.1\r\nHost: " + host_ + ":" + std::to_string(port_) +
                           "\r\nUpgrade: websocket\r\nConnection: Upgrade\r\nSec-WebSocket-Key: " + k +
                           "\r\nSec-WebSocket-Version: 13\r\n\r\n";
    std::string resp;
    bool ok = sendAllBounded(fd, hs.data(), hs.size(), kWsSendTimeoutMs, &running_);
    int hsFail = ok ? 0 : 1;  // 1 send, 2 timeout, 3 recv, 4 closed, 5 too large, 6 bad status
    int hsStatus = 0;
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    while (ok && running_ && resp.find("\r\n\r\n") == std::string::npos) {
      if (std::chrono::steady_clock::now() > deadline) {
        ok = false;
        hsFail = 2;
        break;
      }
      pollfd pf{fd, POLLIN, 0};
      const int waitMs = std::min(250, remainingMs(deadline));
      const int pr = poll(&pf, 1, waitMs > 0 ? waitMs : 0);
      if (pr < 0) {
        if (errno == EINTR) continue;  // retry without extending the absolute deadline
        ok = false;
        hsFail = 3;
        break;
      }
      if (pr == 0) continue;
      char c = 0;
      ssize_t r;
      for (;;) {
        r = recv(fd, &c, 1, MSG_DONTWAIT);
        if (r < 0 && errno == EINTR) {
          if (std::chrono::steady_clock::now() > deadline) {
            ok = false;
            hsFail = 2;
            break;
          }
          continue;
        }
        break;
      }
      if (!ok) break;
      if (r == 0) {
        ok = false;
        hsFail = 4;
        break;
      }
      if (r < 0) {
        if (errno == EAGAIN || errno == EWOULDBLOCK) continue;
        ok = false;
        hsFail = 3;
        break;
      }
      resp += c;
      if (resp.size() > 8192) {
        ok = false;
        hsFail = 5;
        break;
      }
    }
    if (!running_) { close(fd); break; }
    if (ok && resp.find(" 101 ") == std::string::npos) {
      ok = false;
      hsFail = 6;
      if (resp.rfind("HTTP/", 0) == 0) {
        const size_t sp = resp.find(' ');
        if (sp != std::string::npos) {
          const char* s = resp.c_str() + sp + 1;
          char* end = nullptr;
          errno = 0;
          const long code = std::strtol(s, &end, 10);
          if (errno == 0 && end != s && code >= 100 && code <= 999) hsStatus = int(code);
        }
      }
    }
    if (!ok || resp.find(" 101 ") == std::string::npos) {
      sr::soloistVitals().connectFails.fetch_add(1, std::memory_order_relaxed);
      if (lastFail != 3) {
        // Sanitized handshake failure: classify the code/reason, never log raw server text.
        if (hsStatus > 0)
          logWarn("soloist: WebSocket handshake failed (HTTP %d)", hsStatus);
        else if (hsFail == 2)
          logWarn("soloist: WebSocket handshake failed (timeout)");
        else if (hsFail == 4)
          logWarn("soloist: WebSocket handshake failed (connection closed)");
        else if (hsFail == 5)
          logWarn("soloist: WebSocket handshake failed (reply too large)");
        else if (hsFail == 1)
          logWarn("soloist: WebSocket handshake failed (send failed)");
        else
          logWarn("soloist: WebSocket handshake failed (bad status)");
      }
      lastFail = 3;
      close(fd);
      down();
      backoffWaitAndGrow();
      continue;
    }
    const uint64_t getStateSeq = cmdSeq_.fetch_add(1, std::memory_order_relaxed) + 1;
    auto& hv = sr::soloistVitals();
    hv.cmdSent.fetch_add(1, std::memory_order_relaxed);
    hv.lastCmdMs.store(nowMs(), std::memory_order_relaxed);
    bool sent = true;
    {
      std::lock_guard<std::mutex> lk(wsMx_);
      fd_ = fd;
      sent = wsSend(fd_, 1, "{\"type\":\"command\",\"command\":\"get_state\"}", &running_);
    }
    if (!sent) {
      hv.cmdFail.fetch_add(1, std::memory_order_relaxed);
      sr::soloistVitals().connectFails.fetch_add(1, std::memory_order_relaxed);
      if (lastFail != 4)
        logWarn("soloist: wsSend failed (get_state cmd=%llu)", (unsigned long long)getStateSeq);
      {
        std::lock_guard<std::mutex> lk(wsMx_);
        fd_ = -1;
      }
      close(fd);
      lastFail = 4;
      down();
      backoffWaitAndGrow();
      continue;
    }
    logDbg("soloist: command get_state cmd=%llu", (unsigned long long)getStateSeq);
    logInfo("soloist: connected to %s:%u", host_.c_str(), port_);
    timingLog("ws-connect");  // Fix D: handshake success
    lastFail = 0;
    connectedAtMs_ = nowMs();       // Issue #1: the startup grace window starts per connection
    lastTrackChangeMs_ = connectedAtMs_;
    lastHangLogMs_ = 0;
    lastDiagLogMs_ = 0;
    lastSilenceDiagLogMs_ = 0;
    // Do NOT reset backoff here: only a sustained healthy connection / valid status / PCM resets it.
    updateVitals();
    startConnection();  // L5-2: per-connection auth reset + epoch first connect (once per slx)
    readSlxId();  // L5-15: Ready only once sr-launch has published the Soloist identity
    lastSlxIdCheckMs_ = connectedAtMs_;  // the periodic re-read starts one interval after connect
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
    if (slxId_.valid && epochFirstConnectMs_ == 0) epochFirstConnectMs_ = connectedAtMs_;
    // Metadata flows regardless of slx.id: publishHangFile() fails closed on invalid slx.id, so the
    // worst case without the identity file is losing the hang-publish escalation, not the WS stream.
    setLink(SourceLink::Ready);  // (an auth_state saying otherwise follows)
    if (!slxId_.valid && running_)
      logWarn("soloist: slx.id still missing after %d s; continuing without hang supervision", kSlxIdWaitS);
    auto lastIn = std::chrono::steady_clock::now();
    auto lastPing = lastIn;
    std::string msg;
    bool msgActive = false;
    std::chrono::steady_clock::time_point msgStart{};
    std::chrono::steady_clock::time_point msgDeadline{};
    ReadOutcome outcome = ReadOutcome::Ok;  // why the last WebSocket read stopped (L5-2)
    std::chrono::steady_clock::time_point frameStart = lastIn, frameDeadline = lastIn;
    auto tick = [this](uint64_t pollLagMs) { onReadTick(pollLagMs); };
    auto rd = [&](uint8_t* p, size_t n) {
      outcome = readFull(fd, p, n, running_, frameStart, frameDeadline, lastIn, lastPing, wsMx_, tick);
      return outcome == ReadOutcome::Ok;
    };
    auto logMsgStall = [&] {
      const auto elapsed =
          std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - msgStart)
              .count();
      SR_LOG(sr::LogLevel::Warn, "soloist: ws stall (fragmented message took %lld ms)",
             (long long)elapsed);
    };
    while (running_) {
      if (msgActive && std::chrono::steady_clock::now() >= msgDeadline) {
        logMsgStall();
        outcome = ReadOutcome::WsStallTimeout;
        break;
      }
      frameStart = std::chrono::steady_clock::now();
      frameDeadline = frameStart + std::chrono::seconds(kStallAfterS);
      if (msgActive && msgDeadline < frameDeadline) frameDeadline = msgDeadline;
      uint8_t h[2];
      if (!rd(h, 2)) break;
      const uint8_t op = h[0] & 0x0f;
      if ((op == 1 || op == 0) && !msgActive) {
        msgActive = true;
        msgStart = frameStart;
        msgDeadline = frameStart + std::chrono::seconds(kStallAfterS);
      }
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
      // Astra M6: RFC 6455 limits control frames (close 8, ping 9, pong 10) to 125 payload
      // bytes. Reject an oversized one before the mask read or any allocation.
      if ((op == 8 || op == 9 || op == 10) && n > 125) {
        logWarn("soloist: control frame payload %llu over 125 bytes: reconnecting",
                (unsigned long long)n);
        outcome = ReadOutcome::IoError;
        break;
      }
      uint8_t mk[4] = {0, 0, 0, 0};
      if ((h[1] & 0x80) && !rd(mk, 4)) break;
      if (n > kMaxMessage) {
        logWarn("soloist: frame over %zu bytes: reconnecting", kMaxMessage);
        outcome = ReadOutcome::IoError;
        break;
      }
      std::string data(size_t(n), '\0');
      if (n && !rd(reinterpret_cast<uint8_t*>(&data[0]), size_t(n))) break;
      if (msgActive && std::chrono::steady_clock::now() >= msgDeadline) {
        logMsgStall();
        outcome = ReadOutcome::WsStallTimeout;
        break;
      }
      if (h[1] & 0x80)
        for (size_t i = 0; i < data.size(); ++i) data[i] = char(uint8_t(data[i]) ^ mk[i % 4]);
      // One complete frame: Soloist has answered (reset on slx.id change), and the stall streak
      // restarts. Refresh the WS rx clock used by vitals.
      hadAnyFrameEver_.store(true, std::memory_order_relaxed);
      consecutiveStalls_ = 0;
      lastWsRxMs_ = nowMs();
      sr::soloistVitals().lastWsRxMs.store(lastWsRxMs_, std::memory_order_relaxed);
      if (op == 8) {
        outcome = ReadOutcome::PeerClosed;
        break;
      }
      if (op == 9) {
        bool pongSent = false;
        {
          std::lock_guard<std::mutex> lk(wsMx_);
          pongSent = wsSend(fd, 10, data, &running_);
        }
        if (!pongSent) {
          logWarn("soloist: wsSend failed (pong)");
          outcome = ReadOutcome::IoError;
          break;
        }
      } else if (op == 1 || op == 0) {
        if (msg.size() + data.size() > kMaxMessage) {
          logWarn("soloist: message over %zu bytes: reconnecting", kMaxMessage);
          outcome = ReadOutcome::IoError;
          break;
        }
        msg += data;
        if (h[0] & 0x80) {
          msgActive = false;
          try {
            handle(msg);
          } catch (const std::exception& e) {
            logWarn("soloist: event handling failed (%s)", e.what());
          }
          msg.clear();
        }
      }
      // Fix 1: evaluate hang detection only AFTER this frame's state was applied (status, track,
      // input), so a state change that just arrived is never judged on the previous state.
      afterFrameWatch();
    }
    {
      std::lock_guard<std::mutex> lk(wsMx_);
      fd_ = -1;
    }
    wsUp_ = false;
    close(fd);
    // Snapshot epoch auth / playing BEFORE clearing lastStatus_ (Astra B1/B2) so recordDisconnect
    // and its diagnostics judge the state the process ended in, not the cleared one.
    lastAuthReady_ = epochAuthReady_;
    lastWasPlaying_ = (lastStatus_ == "playing");
    lastStatus_.clear();  // its status is asked for again on the next connection
    const int delay = nextBackoffDelayMs();
    if (running_) {
      setLink(SourceLink::Connecting);
      logInfo("soloist: disconnected (%s) backoff=%d ms delay=%d ms", outcomeName(outcome),
              backoffMs_.load(std::memory_order_relaxed), delay);
    }
    if (recordDisconnect(outcome) && publishHangFile(hangPath_.c_str(), "ws-stall"))  // L5-2: only a silent socket counts
      hangPublishedSilentPlaying_ = false;  // the file on disk now names a ws-stall report
    downSince = std::chrono::steady_clock::now();
    waitStop(delay);
    backoffGrow();
  }
}

}  // namespace sr
