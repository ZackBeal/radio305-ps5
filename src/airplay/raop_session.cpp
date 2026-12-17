// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 ZackBeal
#include "airplay/raop_session.hpp"

#include <mbedtls/platform_util.h>

#include <utility>

#include "airplay/raop_crypto.hpp"

namespace sr::airplay {
namespace {

constexpr const char kPublic[] =
    "ANNOUNCE, SETUP, RECORD, PAUSE, FLUSH, TEARDOWN, OPTIONS, GET_PARAMETER, SET_PARAMETER";

bool isSpace(char c) { return c == ' ' || c == '\t' || c == '\r' || c == '\n'; }

std::string_view trim(std::string_view s) {
  while (!s.empty() && isSpace(s.front())) s.remove_prefix(1);
  while (!s.empty() && isSpace(s.back())) s.remove_suffix(1);
  return s;
}

std::string lower(std::string_view s) {
  std::string out(s);
  for (char& c : out) {
    if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
  }
  return out;
}

// Media type of a Content-Type value: the part before ';', trimmed and lowercased.
std::string mediaType(std::string_view contentType) {
  return lower(trim(contentType.substr(0, contentType.find(';'))));
}

// Plain decimal digits only (no sign, no spaces inside), value at most max.
bool parseDecimal(std::string_view s, uint64_t max, uint64_t& out) {
  s = trim(s);
  if (s.empty() || s.size() > 20) return false;
  uint64_t v = 0;
  for (char c : s) {
    if (c < '0' || c > '9') return false;
    v = v * 10 + static_cast<uint64_t>(c - '0');
    if (v > max) return false;
  }
  out = v;
  return true;
}

// Calls fn(lowercased key, trimmed value) for each ';'-separated key=value
// field. Fields without '=' are skipped.
template <typename Fn>
void forEachParam(std::string_view s, Fn&& fn) {
  size_t pos = 0;
  while (pos <= s.size()) {
    size_t end = s.find(';', pos);
    if (end == std::string_view::npos) end = s.size();
    const std::string_view field = trim(s.substr(pos, end - pos));
    pos = end + 1;
    const size_t eq = field.find('=');
    if (eq != std::string_view::npos) {
      fn(lower(trim(field.substr(0, eq))), trim(field.substr(eq + 1)));
    }
  }
}

bool parsePort(std::string_view v, uint16_t& out) {
  uint64_t n = 0;
  if (!parseDecimal(v, 65535, n) || n == 0) return false;
  out = static_cast<uint16_t>(n);
  return true;
}

// The client's control_port and timing_port must both be present and valid.
bool parseTransportPorts(std::string_view transport, uint16_t& control, uint16_t& timing) {
  bool ok = true;
  bool haveControl = false;
  bool haveTiming = false;
  uint16_t c = 0;
  uint16_t t = 0;
  forEachParam(transport, [&](const std::string& key, std::string_view value) {
    if (key == "control_port" && !haveControl) {
      haveControl = true;
      ok = ok && parsePort(value, c);
    } else if (key == "timing_port" && !haveTiming) {
      haveTiming = true;
      ok = ok && parsePort(value, t);
    }
  });
  if (!ok || !haveControl || !haveTiming) return false;
  control = c;
  timing = t;
  return true;
}

struct RtpInfo {
  bool hasSeq = false;
  uint16_t seq = 0;
  uint32_t rtptime = 0;
};

// RTP-Info as sent on RECORD and FLUSH, for example "seq=100;rtptime=4410".
// Unparseable fields are ignored (hasSeq stays false, rtptime stays 0).
RtpInfo parseRtpInfo(std::string_view value) {
  RtpInfo info;
  bool haveRtptime = false;
  forEachParam(value, [&](const std::string& key, std::string_view v) {
    uint64_t n = 0;
    if (key == "seq" && !info.hasSeq && parseDecimal(v, 65535, n)) {
      info.hasSeq = true;
      info.seq = static_cast<uint16_t>(n);
    } else if (key == "rtptime" && !haveRtptime && parseDecimal(v, 0xFFFFFFFFu, n)) {
      haveRtptime = true;
      info.rtptime = static_cast<uint32_t>(n);
    }
  });
  return info;
}

bool isKnownMethod(const std::string& m) {
  return m == "OPTIONS" || m == "ANNOUNCE" || m == "SETUP" || m == "RECORD" || m == "PAUSE" ||
         m == "FLUSH" || m == "TEARDOWN" || m == "GET_PARAMETER" || m == "SET_PARAMETER";
}

// Trim ASCII spaces and tabs only (the DACP header padding).
std::string_view trimSpaceTab(std::string_view s) {
  while (!s.empty() && (s.front() == ' ' || s.front() == '\t')) s.remove_prefix(1);
  while (!s.empty() && (s.back() == ' ' || s.back() == '\t')) s.remove_suffix(1);
  return s;
}

bool isValidDacpId(std::string_view s) {
  if (s.empty() || s.size() > 32) return false;
  for (char c : s) {
    const bool ok = (c >= '0' && c <= '9') || (c >= 'A' && c <= 'F') || (c >= 'a' && c <= 'f');
    if (!ok) return false;
  }
  return true;
}

bool isValidActiveRemote(std::string_view s) {
  if (s.empty() || s.size() > 16) return false;
  for (char c : s) {
    if (c < '0' || c > '9') return false;
  }
  return true;
}

// True when value is empty (header absent) or ASCII digits only. A CSeq
// with anything else (CR, LF, spaces, letters) is never echoed back, so
// header injection and response splitting through CSeq are impossible.
bool isValidCSeq(std::string_view s) {
  for (char c : s) {
    if (c < '0' || c > '9') return false;
  }
  return true;
}

bool allowedIn(const std::string& m, SessionState s) {
  if (s == SessionState::Closed) return false;
  if (m == "OPTIONS") return true;
  switch (s) {
    case SessionState::Init:
      return m == "ANNOUNCE";
    case SessionState::Announced:
      return m == "ANNOUNCE" || m == "SETUP" || m == "SET_PARAMETER" || m == "GET_PARAMETER" ||
             m == "PAUSE" || m == "TEARDOWN";
    case SessionState::Setup:
      return m == "RECORD" || m == "SET_PARAMETER" || m == "GET_PARAMETER" || m == "PAUSE" ||
             m == "TEARDOWN";
    case SessionState::Recording:
      return m == "RECORD" || m == "FLUSH" || m == "SET_PARAMETER" || m == "GET_PARAMETER" ||
             m == "PAUSE" || m == "TEARDOWN";
    case SessionState::Closed:
      return false;
  }
  return false;
}

}  // namespace

RaopSession::RaopSession(SessionConfig config, SessionCallbacks callbacks)
    : cfg_(std::move(config)), cb_(std::move(callbacks)) {}

RaopSession::Reply RaopSession::reply(int status, const char* reason) {
  Reply r;
  r.status = status;
  r.reason = reason;
  return r;
}

std::string RaopSession::handleRequest(const rtsp::Request& req) {
  const std::string cseq = req.header("CSeq");
  const std::string challenge = req.header("Apple-Challenge");
  const std::string& m = req.method;

  const bool cseqValid = isValidCSeq(cseq);

  std::string appleResponse;
  Reply r;
  if (!cseqValid) {
    r = reply(400, "Bad Request");
  } else if (state_ == SessionState::Closed) {
    r = reply(455, "Method Not Valid in This State");
  } else if (!challenge.empty() &&
      !signAppleChallenge(challenge, cfg_.localIpv4.data(), 4, cfg_.mac.data(), appleResponse,
                          cfg_.privateKeyPem)) {
    appleResponse.clear();
    r = reply(400, "Bad Request");
  } else if (!isKnownMethod(m)) {
    r = reply(405, "Method Not Allowed");
    r.headers.emplace_back("Public", kPublic);
  } else if (!allowedIn(m, state_)) {
    r = reply(455, "Method Not Valid in This State");
  } else if (m == "OPTIONS") {
    r = handleOptions();
  } else if (m == "ANNOUNCE") {
    r = handleAnnounce(req);
  } else if (m == "SETUP") {
    r = handleSetup(req);
  } else if (m == "RECORD") {
    r = handleRecord(req);
  } else if (m == "FLUSH") {
    r = handleFlush(req);
  } else if (m == "SET_PARAMETER") {
    r = handleSetParameter(req);
  } else if (m == "TEARDOWN") {
    r = handleTeardown();
  } else if (m == "GET_PARAMETER") {
    if (req.body.find("volume") != std::string::npos) {
      r.body = "volume: 0.000000\r\n";
      r.headers.emplace_back("Content-Type", "text/parameters");
    }
  }
  // Otherwise PAUSE: acknowledged with an empty 200. GET_PARAMETER without
  // a volume request also gets an empty 200.

  // DACP identity hygiene: latch only on an accepted request from the dispatched
  // session (status 2xx/3xx), so an unauth RTSP peer sending bad requests cannot
  // replace the session's remote-control identity by name alone. AirPlay 1 has
  // no real authentication (LAN-trust model): this is hygiene, not auth; a new
  // RTSP connection can still supersede the current sender legitimately.
  // Invalid values are ignored per field and never replace the last valid ones.
  if (cseqValid && state_ != SessionState::Closed && r.status >= 200 && r.status < 400) {
    const std::string dacpRaw = req.header("DACP-ID");
    const std::string_view dacp = trimSpaceTab(dacpRaw);
    if (isValidDacpId(dacp)) dacpId_.assign(dacp);
    const std::string remoteRaw = req.header("Active-Remote");
    const std::string_view remote = trimSpaceTab(remoteRaw);
    if (isValidActiveRemote(remote)) activeRemote_.assign(remote);
    if (!dacpId_.empty() && !activeRemote_.empty() &&
        (dacpId_ != reportedDacpId_ || activeRemote_ != reportedActiveRemote_)) {
      reportedDacpId_ = dacpId_;
      reportedActiveRemote_ = activeRemote_;
      if (cb_.onDacp) cb_.onDacp(dacpId_, activeRemote_);
    }
  }

  // Built here rather than with rtsp::buildResponse, which always adds
  // "Server: Radio305/0.1" and would duplicate the AirTunes Server header.
  std::string out = "RTSP/1.0 " + std::to_string(r.status) + " " + r.reason + "\r\n";
  if (cseqValid && !cseq.empty()) out += "CSeq: " + cseq + "\r\n";
  out += "Server: AirTunes/105.1\r\n";
  if (!appleResponse.empty()) out += "Apple-Response: " + appleResponse + "\r\n";
  for (const auto& h : r.headers) out += h.first + ": " + h.second + "\r\n";
  if (r.closeConnection) out += "Connection: close\r\n";
  out += "Content-Length: " + std::to_string(r.body.size()) + "\r\n\r\n";
  out += r.body;
  return out;
}

RaopSession::Reply RaopSession::handleOptions() {
  Reply r;
  r.headers.emplace_back("Public", kPublic);
  return r;
}

RaopSession::Reply RaopSession::handleAnnounce(const rtsp::Request& req) {
  SdpInfo info;
  if (!parseSdp(req.body, info)) return reply(400, "Bad Request");

  uint8_t key[16] = {};
  uint8_t iv[16] = {};
  if (info.encrypted &&
      (!decryptRsaAesKey(info.rsaaeskeyB64, key, cfg_.privateKeyPem) ||
       !parseAesIv(info.aesivB64, iv))) {
    mbedtls_platform_zeroize(key, sizeof key);
    mbedtls_platform_zeroize(iv, sizeof iv);
    return reply(400, "Bad Request");
  }

  sdp_ = std::move(info);
  state_ = SessionState::Announced;
  if (cb_.onAnnounce) cb_.onAnnounce(sdp_, key, iv, sdp_.encrypted);
  // The callback copied the key/iv into its own session state: wipe our copies.
  mbedtls_platform_zeroize(key, sizeof key);
  mbedtls_platform_zeroize(iv, sizeof iv);
  return Reply{};
}

RaopSession::Reply RaopSession::handleSetup(const rtsp::Request& req) {
  uint16_t control = 0;
  uint16_t timing = 0;
  if (!parseTransportPorts(req.header("Transport"), control, timing)) {
    return reply(400, "Bad Request");
  }

  state_ = SessionState::Setup;
  Reply r;
  r.headers.emplace_back(
      "Transport", "RTP/AVP/UDP;unicast;mode=record;server_port=" + std::to_string(cfg_.serverPort) +
                       ";control_port=" + std::to_string(cfg_.controlPort) +
                       ";timing_port=" + std::to_string(cfg_.timingPort));
  r.headers.emplace_back("Session", "1");
  r.headers.emplace_back("Audio-Jack-Status", "connected; type=analog");
  if (cb_.onSetup) cb_.onSetup(control, timing);
  return r;
}

RaopSession::Reply RaopSession::handleRecord(const rtsp::Request& req) {
  const RtpInfo info = parseRtpInfo(req.header("RTP-Info"));
  state_ = SessionState::Recording;
  Reply r;
  r.headers.emplace_back("Audio-Latency", std::to_string(cfg_.audioLatency));
  if (cb_.onRecord) cb_.onRecord(info.hasSeq, info.seq, info.rtptime);
  return r;
}

RaopSession::Reply RaopSession::handleFlush(const rtsp::Request& req) {
  const RtpInfo info = parseRtpInfo(req.header("RTP-Info"));
  if (cb_.onFlush) cb_.onFlush(info.hasSeq, info.seq, info.rtptime);
  return Reply{};
}

RaopSession::Reply RaopSession::handleSetParameter(const rtsp::Request& req) {
  const std::string type = mediaType(req.header("Content-Type"));
  const auto* bytes = reinterpret_cast<const uint8_t*>(req.body.data());
  const size_t len = req.body.size();

  if (type == "text/parameters") {
    // Only a "volume:" line is acted on; other lines are ignored, so this
    // still succeeds when the body carries no volume.
    float volumeDb = 0.0f;
    if (parseVolumeParameter(req.body, volumeDb) && cb_.onVolume) cb_.onVolume(volumeDb);
  } else if (type == "application/x-dmap-tagged") {
    TrackMeta meta;
    if (!parseDmap(bytes, len, meta)) return reply(400, "Bad Request");
    if (cb_.onMetadata) cb_.onMetadata(meta);
  } else if (type == "image/jpeg" || type == "image/png" || type == "image/none") {
    if (cb_.onCover) {
      const std::string_view mime = type == "image/png"    ? "image/png"
                                    : type == "image/none" ? "image/none"
                                                           : "image/jpeg";
      if (type == "image/none" || len == 0) {
        cb_.onCover(mime, nullptr, 0);
      } else {
        cb_.onCover(mime, bytes, len);
      }
    }
  }
  // Any other content type is ignored with a 200.
  return Reply{};
}

RaopSession::Reply RaopSession::handleTeardown() {
  dacpId_.clear();
  activeRemote_.clear();
  reportedDacpId_.clear();
  reportedActiveRemote_.clear();
  state_ = SessionState::Closed;
  if (cb_.onTeardown) cb_.onTeardown();
  Reply r;
  r.closeConnection = true;
  return r;
}

}  // namespace sr::airplay
