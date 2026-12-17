// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 ZackBeal
#include "ssdp.hpp"

#include <algorithm>
#include <cctype>
#include <utility>

namespace sr::dlna {
namespace {

constexpr const char* kServer = "Linux/5.0 UPnP/1.0 Radio305/0.1";
constexpr const char* kMulticastHost = "239.255.255.250:1900";
constexpr const char* kRootDevice = "upnp:rootdevice";
constexpr const char* kMediaRenderer = "urn:schemas-upnp-org:device:MediaRenderer:1";
constexpr const char* kAvTransport = "urn:schemas-upnp-org:service:AVTransport:1";
constexpr const char* kConnectionManager = "urn:schemas-upnp-org:service:ConnectionManager:1";
constexpr const char* kRenderingControl = "urn:schemas-upnp-org:service:RenderingControl:1";
constexpr const char* kDiscovered = "ssdp:discover";

// One advertised notification type and the USN that goes with it.
struct NtUsn {
  std::string nt;
  std::string usn;
};

std::vector<NtUsn> advertised(const SsdpConfig& cfg) {
  return {
      {kRootDevice, cfg.uuid + "::" + kRootDevice},
      {cfg.uuid, cfg.uuid},
      {kMediaRenderer, cfg.uuid + "::" + kMediaRenderer},
      {kAvTransport, cfg.uuid + "::" + kAvTransport},
      {kConnectionManager, cfg.uuid + "::" + kConnectionManager},
      {kRenderingControl, cfg.uuid + "::" + kRenderingControl},
  };
}

std::string_view trim(std::string_view s) {
  while (!s.empty() && (s.front() == ' ' || s.front() == '\t')) s.remove_prefix(1);
  while (!s.empty() && (s.back() == ' ' || s.back() == '\t')) s.remove_suffix(1);
  return s;
}

std::string lower(std::string_view s) {
  std::string out(s);
  std::transform(out.begin(), out.end(), out.begin(),
                 [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
  return out;
}

// Lowercased value with surrounding whitespace and one optional pair of
// surrounding double quotes removed (common control points send MAN unquoted).
std::string normalized(std::string_view s) {
  s = trim(s);
  if (s.size() >= 2 && s.front() == '"' && s.back() == '"') s = s.substr(1, s.size() - 2);
  return lower(trim(s));
}

// "M-SEARCH * HTTP/1.1" with any run of spaces/tabs between the tokens and
// case-insensitive method/version.
bool isSearchRequest(std::string_view line) {
  std::string_view tok[3];
  int n = 0;
  size_t i = 0;
  while (i < line.size() && n < 3) {
    while (i < line.size() && (line[i] == ' ' || line[i] == '\t')) ++i;
    if (i >= line.size()) break;
    size_t j = i;
    while (j < line.size() && line[j] != ' ' && line[j] != '\t') ++j;
    tok[n++] = line.substr(i, j - i);
    i = j;
  }
  if (n != 3) return false;
  return lower(tok[0]) == "m-search" && tok[1] == "*" && lower(tok[2]) == "http/1.1";
}

std::string notifyBody(const SsdpConfig& cfg, const NtUsn& p, bool alive) {
  std::string b = "NOTIFY * HTTP/1.1\r\nHOST: ";
  b += kMulticastHost;
  b += "\r\n";
  if (alive) {
    b += "CACHE-CONTROL: max-age=" + std::to_string(cfg.announceIntervalSec) + "\r\n";
    b += "LOCATION: " + cfg.descriptionUrl + "\r\n";
  }
  b += "NT: " + p.nt + "\r\n";
  b += alive ? "NTS: ssdp:alive\r\n" : "NTS: ssdp:byebye\r\n";
  if (alive) b += std::string("SERVER: ") + kServer + "\r\n";
  b += "USN: " + p.usn + "\r\n\r\n";
  return b;
}

// ST in the reply is the advertised NT that matched (for "ssdp:all", each
// reply carries its own NT); USN is that NT's paired USN.
std::string searchBody(const SsdpConfig& cfg, const NtUsn& p) {
  std::string b = "HTTP/1.1 200 OK\r\n";
  b += "CACHE-CONTROL: max-age=" + std::to_string(cfg.announceIntervalSec) + "\r\n";
  b += "EXT:\r\n";
  b += "LOCATION: " + cfg.descriptionUrl + "\r\n";
  b += std::string("SERVER: ") + kServer + "\r\n";
  b += "ST: " + p.nt + "\r\n";
  b += "USN: " + p.usn + "\r\n\r\n";
  return b;
}

}  // namespace

Ssdp::Ssdp(SsdpConfig cfg) : cfg_(std::move(cfg)) {}

std::vector<SsdpPacket> Ssdp::alivePackets() const {
  std::vector<SsdpPacket> out;
  for (const auto& p : advertised(cfg_)) out.push_back({notifyBody(cfg_, p, true)});
  return out;
}

std::vector<SsdpPacket> Ssdp::byebyePackets() const {
  std::vector<SsdpPacket> out;
  for (const auto& p : advertised(cfg_)) out.push_back({notifyBody(cfg_, p, false)});
  return out;
}

std::vector<SsdpPacket> Ssdp::onSearch(std::string_view datagram) const {
  const size_t firstEnd = datagram.find('\n');
  if (firstEnd == std::string_view::npos) return {};
  std::string_view requestLine = datagram.substr(0, firstEnd);
  if (!requestLine.empty() && requestLine.back() == '\r') requestLine.remove_suffix(1);
  if (!isSearchRequest(requestLine)) return {};

  std::string man, st;
  bool haveMan = false, haveSt = false;
  size_t pos = firstEnd + 1;  // just past the request line
  while (pos < datagram.size()) {
    const size_t end = datagram.find('\n', pos);
    std::string_view line =
        datagram.substr(pos, end == std::string_view::npos ? std::string_view::npos : end - pos);
    pos = end == std::string_view::npos ? datagram.size() : end + 1;
    if (!line.empty() && line.back() == '\r') line.remove_suffix(1);
    if (line.empty()) break;  // blank line: end of the headers
    const size_t colon = line.find(':');
    if (colon == std::string_view::npos) continue;
    const std::string name = lower(trim(line.substr(0, colon)));
    const std::string value(trim(line.substr(colon + 1)));
    if (name == "man" && !haveMan) man = value, haveMan = true;
    else if (name == "st" && !haveSt) st = value, haveSt = true;
  }
  if (!haveMan || normalized(man) != kDiscovered || !haveSt) return {};
  const std::string stLower = lower(st);
  if (stLower == "ssdp:all") {
    std::vector<SsdpPacket> out;
    for (const auto& p : advertised(cfg_)) out.push_back({searchBody(cfg_, p)});
    return out;
  }
  // Exact (case-insensitive) service-type match only: no prefix or wildcard.
  for (const auto& p : advertised(cfg_)) {
    if (lower(p.nt) == stLower) return {{searchBody(cfg_, p)}};
  }
  return {};
}

}  // namespace sr::dlna
