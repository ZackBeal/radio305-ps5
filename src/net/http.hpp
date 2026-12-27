// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 ZackBeal
#pragma once
// Small network helpers for the console (no libc resolver there): TCP connect with a real
// timeout, an A-record lookup against a given DNS server, and an HTTP GET that can do HTTPS
// (mbedTLS, certificates checked against a CA bundle) and follow redirects.
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace sr::net {

uint32_t rnd32();
// Connected TCP socket or -1 (errno set); connect is bounded by timeoutMs.
int tcpConnect(uint32_t ipv4 /* network order */, uint16_t port, int timeoutMs);
bool sendAll(int fd, const void* p, size_t n);
// Sends exactly n bytes under one absolute monotonic deadline (timeoutMs total). Waits with
// poll(POLLOUT) between MSG_DONTWAIT sends, retries EINTR, and returns false on timeout/error.
// When `running` is non-null and turns false, gives up promptly (poll slices are bounded).
bool sendAllBounded(int fd, const void* p, size_t n, uint32_t timeoutMs,
                    const std::atomic<bool>* running = nullptr);
// A-record lookup against `server` (IPv4 string): every address, empty on failure.
std::vector<uint32_t> dnsAll(const std::string& server, const std::string& name);
uint32_t dnsA(const std::string& server, const std::string& name);

struct HttpOptions {
  std::string caFile;                      // set: https:// over TLS, checked against it; empty: https:// fetched as http://
  std::string userAgent = "radio305";
  int redirects = 0;                       // 3xx followed at most this many times
  int* status = nullptr;                   // out: the last HTTP status (0 = no answer)
};
// GET; the body on a 200, else empty. Blocking: call it off the audio threads.
std::vector<uint8_t> httpGet(const std::string& dns, const std::string& url, const HttpOptions& o = {});

// Exposed for tests: "scheme://host[:port]/path" -> parts (false = not http / https).
struct Url {
  bool https = false;
  std::string host, path;
  uint16_t port = 80;
};
bool parseUrl(const std::string& url, Url& u);
// A redirect's Location against the URL it came from (absolute, or a path on the same host).
std::string resolveLocation(const Url& from, const std::string& location);
// Splits a raw response: status, Location header, body. false = not HTTP.
bool parseResponse(const std::vector<uint8_t>& raw, int& status, std::string& location, std::vector<uint8_t>& body);

}  // namespace sr::net
