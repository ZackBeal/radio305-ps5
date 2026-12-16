// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 ZackBeal
// airplay source end-to-end on loopback: RTSP OPTIONS, encrypted ANNOUNCE with
// verbatim ALAC, SETUP, RECORD, timing replies, ignored sender volume, DMAP metadata, a PNG
// cover, encrypted RTP audio through the jitter buffer into the PcmPipeline,
// a resend exchange, active and paused gating, FLUSH, TEARDOWN, supersede of
// a stale client, double start, and a fast stop() with a client connected.
#undef NDEBUG
#include <arpa/inet.h>
#include <netinet/in.h>
#include <poll.h>
#include <signal.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>

#include <mbedtls/aes.h>
#include <mbedtls/ctr_drbg.h>
#include <mbedtls/entropy.h>
#include <mbedtls/pk.h>
#include <mbedtls/rsa.h>

#include <atomic>
#include <cassert>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "airplay/raop_crypto.hpp"
#include "art/cover_art.hpp"
#include "audio/pcm_pipeline.hpp"
#include "source/airplay_source.hpp"

using namespace std::chrono_literals;
namespace ap = sr::airplay;

namespace {

constexpr uint32_t kSamplesPerPacket = 64;  // verbatim ALAC frames per RTP packet

const uint8_t kAesKey[16] = {0x5a, 0x11, 0x3c, 0xe0, 0x07, 0x9b, 0x42, 0xfe,
                             0x10, 0x88, 0xc3, 0x6d, 0x21, 0x9a, 0x5e, 0x04};
const uint8_t kAesIv[16] = {0x2a, 0x2a, 0x2a, 0x2a, 0x2a, 0x2a, 0x2a, 0x2a,
                            0x2a, 0x2a, 0x2a, 0x2a, 0x2a, 0x2a, 0x2a, 0x2a};

struct TestRng {
  mbedtls_entropy_context entropy;
  mbedtls_ctr_drbg_context drbg;
  TestRng() {
    mbedtls_entropy_init(&entropy);
    mbedtls_ctr_drbg_init(&drbg);
    static const unsigned char pers[] = "airplay_source_test";
    const int rc = mbedtls_ctr_drbg_seed(&drbg, mbedtls_entropy_func, &entropy, pers, sizeof pers - 1);
    assert(rc == 0);
  }
  ~TestRng() {
    mbedtls_ctr_drbg_free(&drbg);
    mbedtls_entropy_free(&entropy);
  }
  TestRng(const TestRng&) = delete;
  TestRng& operator=(const TestRng&) = delete;
};

struct TestKey {
  mbedtls_pk_context pk;
  TestKey() { mbedtls_pk_init(&pk); }
  ~TestKey() { mbedtls_pk_free(&pk); }
  TestKey(const TestKey&) = delete;
  TestKey& operator=(const TestKey&) = delete;
};

// RSA-OAEP(SHA-1) wrap of the AES key to the published key, as the sender does.
std::string encryptAesKeyB64(const uint8_t key[16], TestRng& rng) {
  TestKey k;
  const char* pem = ap::kRaopPrivateKeyPem;
  const int parsed = mbedtls_pk_parse_key(&k.pk, reinterpret_cast<const unsigned char*>(pem),
                                          std::strlen(pem) + 1, nullptr, 0,
                                          mbedtls_ctr_drbg_random, &rng.drbg);
  assert(parsed == 0);
  mbedtls_rsa_context* rsa = mbedtls_pk_rsa(k.pk);
  assert(rsa != nullptr);
  assert(mbedtls_rsa_set_padding(rsa, MBEDTLS_RSA_PKCS_V21, MBEDTLS_MD_SHA1) == 0);
  unsigned char ct[256] = {};
  assert(mbedtls_rsa_rsaes_oaep_encrypt(rsa, mbedtls_ctr_drbg_random, &rng.drbg, nullptr, 0, 16,
                                        key, ct) == 0);
  return ap::base64Encode(ct, sizeof ct);
}

void appendBe32(std::vector<uint8_t>& out, uint32_t v) {
  for (int shift = 24; shift >= 0; shift -= 8) out.push_back(static_cast<uint8_t>((v >> shift) & 0xff));
}

void appendTlv(std::string& out, const char (&tag)[5], const std::string& payload) {
  out.append(tag, 4);
  for (int shift = 24; shift >= 0; shift -= 8)
    out.push_back(static_cast<char>((static_cast<uint32_t>(payload.size()) >> shift) & 0xff));
  out += payload;
}

std::string dmapBody(const std::string& title, const std::string& artist, const std::string& album) {
  std::string inner;
  appendTlv(inner, "minm", title);
  appendTlv(inner, "asar", artist);
  appendTlv(inner, "asal", album);
  std::string out;
  appendTlv(out, "mlit", inner);
  return out;
}

// Minimal AppleLossless SDP with the RSA-wrapped key and IV.
std::string sdpBody(const std::string& rsaB64, const std::string& ivB64, uint8_t payloadType = 96) {
  const std::string pt = std::to_string(payloadType);
  std::string s =
      "v=0\r\n"
      "o=iTunes 3412345678 0 IN IP4 127.0.0.1\r\n"
      "s=iTunes\r\n"
      "c=IN IP4 127.0.0.1\r\n"
      "t=0 0\r\n"
      "m=audio 0 RTP/AVP " +
      pt +
      "\r\n"
      "a=rtpmap:" +
      pt +
      " AppleLossless\r\n"
      "a=fmtp:" +
      pt +
      " 352 0 16 40 10 14 2 255 0 0 44100\r\n";
  s += "a=rsaaeskey:" + rsaB64 + "\r\n";
  s += "a=aesiv:" + ivB64 + "\r\n";
  s += "a=min-latency:11025\r\n";
  return s;
}

// MSB-first bit writer for hand-built verbatim ALAC packets.
class BitWriter {
 public:
  void write(uint32_t value, uint32_t numBits) {
    for (int i = static_cast<int>(numBits) - 1; i >= 0; --i) {
      if (bitPos_ % 8 == 0) bytes_.push_back(0);
      if (((value >> i) & 1u) != 0) {
        bytes_.back() = static_cast<uint8_t>(bytes_.back() | (1u << (7 - (bitPos_ % 8))));
      }
      ++bitPos_;
    }
  }
  const std::vector<uint8_t>& bytes() const { return bytes_; }

 private:
  std::vector<uint8_t> bytes_;
  uint32_t bitPos_ = 0;
};

// Verbatim stereo ALAC packet (ID_CPE, escape flag, big-endian samples, ID_END)
// for a tone starting at frame firstFrame.
std::vector<uint8_t> verbatimAlac(uint32_t firstFrame) {
  BitWriter w;
  w.write(1, 3);   // ID_CPE
  w.write(0, 4);   // element instance tag
  w.write(0, 12);  // unused header bits
  w.write(0x9, 4); // hasSize=1, bytesShifted=0, escapeFlag=1
  w.write(kSamplesPerPacket, 32);
  for (uint32_t i = 0; i < kSamplesPerPacket; ++i) {
    const double t = static_cast<double>(firstFrame + i);
    const auto v = static_cast<int16_t>(6000.0 * std::sin(2.0 * 3.141592653589793 * 440.0 * t / 44100.0));
    w.write(static_cast<uint16_t>(v), 16);  // left
    w.write(static_cast<uint16_t>(v), 16);  // right
  }
  w.write(7, 3);  // ID_END
  return w.bytes();
}

// AES-128-CBC encryption of an ALAC payload, the sender's side of the
// decryption the source does: whole blocks encrypted, the tail copied.
std::vector<uint8_t> encryptPayload(const std::vector<uint8_t>& plain) {
  std::vector<uint8_t> out = plain;
  const size_t full = plain.size() / 16 * 16;
  if (full == 0) return out;
  mbedtls_aes_context ctx;
  mbedtls_aes_init(&ctx);
  const int rc = mbedtls_aes_setkey_enc(&ctx, kAesKey, 128);
  assert(rc == 0);
  uint8_t iv[16];
  std::memcpy(iv, kAesIv, sizeof iv);
  const int crc = mbedtls_aes_crypt_cbc(&ctx, MBEDTLS_AES_ENCRYPT, full, iv, plain.data(), out.data());
  assert(crc == 0);
  mbedtls_aes_free(&ctx);
  return out;
}

std::vector<uint8_t> rtpPacket(uint16_t seq, uint32_t ts, const std::vector<uint8_t>& payload,
                               uint8_t payloadType = 96) {
  std::vector<uint8_t> p = {0x80, static_cast<uint8_t>(payloadType & 0x7F), 0, 0, 0, 0, 0, 0,
                            0x11, 0x22, 0x33, 0x44};
  p[2] = static_cast<uint8_t>(seq >> 8);
  p[3] = static_cast<uint8_t>(seq & 0xFF);
  for (int i = 0; i < 4; ++i) p[4 + static_cast<size_t>(i)] = static_cast<uint8_t>(ts >> (24 - 8 * i));
  p.insert(p.end(), payload.begin(), payload.end());
  return p;
}

// Encrypted RTP audio packet for sequence seq (timestamp = seq * 64).
std::vector<uint8_t> audioPacket(uint16_t seq, uint8_t payloadType = 96) {
  const uint32_t first = static_cast<uint32_t>(seq) * kSamplesPerPacket;
  return rtpPacket(seq, first, encryptPayload(verbatimAlac(first)), payloadType);
}

std::string dataOf(const std::vector<uint8_t>& v) { return std::string(v.begin(), v.end()); }

void appendStr(std::vector<uint8_t>& out, const char* s) {
  while (*s != '\0') out.push_back(static_cast<uint8_t>(*s++));
}

uint32_t pngCrc(const uint8_t* p, size_t n) {
  uint32_t crc = 0xFFFFFFFFu;
  for (size_t i = 0; i < n; ++i) {
    crc ^= p[i];
    for (int k = 0; k < 8; ++k) crc = (crc >> 1) ^ (0xEDB88320u & (0u - (crc & 1u)));
  }
  return crc ^ 0xFFFFFFFFu;
}

void pngChunk(std::vector<uint8_t>& out, const char* name, const std::vector<uint8_t>& data) {
  appendBe32(out, static_cast<uint32_t>(data.size()));
  const size_t crcStart = out.size();
  appendStr(out, name);
  out.insert(out.end(), data.begin(), data.end());
  appendBe32(out, pngCrc(out.data() + crcStart, 4 + data.size()));
}

// Smallest useful PNG: 2x2 RGB with stored (uncompressed) zlib blocks.
std::vector<uint8_t> makeTinyPng() {
  std::vector<uint8_t> ihdr;
  appendBe32(ihdr, 2);
  appendBe32(ihdr, 2);
  ihdr.push_back(8);  // bit depth
  ihdr.push_back(2);  // colour type RGB
  ihdr.push_back(0);
  ihdr.push_back(0);
  ihdr.push_back(0);
  const uint8_t raw[] = {0, 255, 0, 0, 0, 255, 0, 0, 0, 0, 255, 255, 255, 0};
  uint32_t a = 1;
  uint32_t b = 0;
  for (const uint8_t c : raw) {
    a = (a + c) % 65521;
    b = (b + a) % 65521;
  }
  std::vector<uint8_t> idat = {0x78, 0x01, 0x01};  // zlib header, final stored block
  const auto len = static_cast<uint16_t>(sizeof raw);
  idat.push_back(static_cast<uint8_t>(len & 0xFF));
  idat.push_back(static_cast<uint8_t>((len >> 8) & 0xFF));
  const auto nlen = static_cast<uint16_t>(~len);
  idat.push_back(static_cast<uint8_t>(nlen & 0xFF));
  idat.push_back(static_cast<uint8_t>((nlen >> 8) & 0xFF));
  idat.insert(idat.end(), raw, raw + sizeof raw);
  appendBe32(idat, (b << 16) | a);
  std::vector<uint8_t> out = {137, 80, 78, 71, 13, 10, 26, 10};
  pngChunk(out, "IHDR", ihdr);
  pngChunk(out, "IDAT", idat);
  pngChunk(out, "IEND", {});
  return out;
}

// Loopback TCP client to the RTSP port, with a 3 s receive timeout.
int connectTcp(uint16_t port) {
  const int fd = ::socket(AF_INET, SOCK_STREAM, 0);
  assert(fd >= 0);
  timeval tv{};
  tv.tv_sec = 3;
  ::setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);
  sockaddr_in a{};
  a.sin_family = AF_INET;
  a.sin_port = htons(port);
  ::inet_pton(AF_INET, "127.0.0.1", &a.sin_addr);
  const int rc = ::connect(fd, reinterpret_cast<sockaddr*>(&a), sizeof a);
  assert(rc == 0);
  return fd;
}

// Loopback UDP socket bound to 127.0.0.1:0, with a 2 s receive timeout.
int udpSocket(uint16_t& portOut) {
  const int fd = ::socket(AF_INET, SOCK_DGRAM, 0);
  assert(fd >= 0);
  sockaddr_in a{};
  a.sin_family = AF_INET;
  a.sin_port = 0;
  ::inet_pton(AF_INET, "127.0.0.1", &a.sin_addr);
  const int rc = ::bind(fd, reinterpret_cast<sockaddr*>(&a), sizeof a);
  assert(rc == 0);
  sockaddr_in got{};
  socklen_t gl = sizeof got;
  ::getsockname(fd, reinterpret_cast<sockaddr*>(&got), &gl);
  portOut = ntohs(got.sin_port);
  timeval tv{};
  tv.tv_sec = 2;
  ::setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);
  return fd;
}

void sendLoopback(int fd, const std::vector<uint8_t>& data, uint16_t port) {
  sockaddr_in to{};
  to.sin_family = AF_INET;
  to.sin_port = htons(port);
  ::inet_pton(AF_INET, "127.0.0.1", &to.sin_addr);
  const ssize_t n = ::sendto(fd, data.data(), data.size(), 0, reinterpret_cast<sockaddr*>(&to), sizeof to);
  assert(n == static_cast<ssize_t>(data.size()));
}

// One datagram, or empty after timeoutMs.
std::vector<uint8_t> recvDatagram(int fd, int timeoutMs) {
  std::vector<uint8_t> out;
  pollfd p{};
  p.fd = fd;
  p.events = POLLIN;
  if (::poll(&p, 1, timeoutMs) <= 0) return out;
  uint8_t buf[2048];
  const ssize_t n = ::recv(fd, buf, sizeof buf, 0);
  if (n > 0) out.assign(buf, buf + n);
  return out;
}

bool sendAllFd(int fd, const std::string& data) {
  size_t sent = 0;
  while (sent < data.size()) {
    const ssize_t n = ::send(fd, data.data() + sent, data.size() - sent, MSG_NOSIGNAL);
    if (n <= 0) return false;
    sent += static_cast<size_t>(n);
  }
  return true;
}

size_t contentLength(const std::string& headers) {
  const std::string key = "Content-Length: ";
  const size_t p = headers.find(key);
  if (p == std::string::npos) return 0;
  return static_cast<size_t>(std::strtoul(headers.c_str() + p + key.size(), nullptr, 10));
}

// Reads one RTSP response: headers plus the Content-Length body. Returns what
// arrived (empty on EOF before any bytes).
std::string readResponse(int fd) {
  std::string buf;
  char chunk[2048];
  size_t total = std::string::npos;
  for (;;) {
    if (total == std::string::npos) {
      const size_t hdrEnd = buf.find("\r\n\r\n");
      if (hdrEnd != std::string::npos) {
        total = hdrEnd + 4 + contentLength(buf.substr(0, hdrEnd + 4));
      }
    }
    if (total != std::string::npos && buf.size() >= total) return buf.substr(0, total);
    const ssize_t n = ::recv(fd, chunk, sizeof chunk, 0);
    if (n <= 0) return buf;
    buf.append(chunk, static_cast<size_t>(n));
  }
}

// One RTSP request/response exchange on an open connection.
std::string request(int fd, const std::string& method, int cseq, const std::string& extraHeaders = "",
                    const std::string& body = "") {
  std::string req = method + " rtsp://127.0.0.1/1234 RTSP/1.0\r\nCSeq: " + std::to_string(cseq) + "\r\n" +
                    extraHeaders;
  if (!body.empty()) req += "Content-Length: " + std::to_string(body.size()) + "\r\n";
  req += "\r\n" + body;
  assert(sendAllFd(fd, req));
  return readResponse(fd);
}

int statusOf(const std::string& resp) {
  if (resp.size() < 12 || resp.compare(0, 9, "RTSP/1.0 ") != 0) return -1;
  return std::stoi(resp.substr(9, 3));
}

std::string headerOf(const std::string& resp, const std::string& name) {
  const std::string key = "\r\n" + name + ": ";
  const size_t p = resp.find(key);
  if (p == std::string::npos) return {};
  const size_t start = p + key.size();
  return resp.substr(start, resp.find("\r\n", start) - start);
}

uint16_t portParam(const std::string& transport, const std::string& key) {
  const size_t p = transport.find(key);
  if (p == std::string::npos) return 0;
  return static_cast<uint16_t>(std::strtoul(transport.c_str() + p + key.size(), nullptr, 10));
}

template <typename Pred>
bool waitFor(Pred pred, int timeoutMs = 3000) {
  const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeoutMs);
  while (std::chrono::steady_clock::now() < deadline) {
    if (pred()) return true;
    std::this_thread::sleep_for(10ms);
  }
  return pred();
}

// Drains the pipeline the way the sink does, counting real and non-zero frames.
struct Consumer {
  explicit Consumer(sr::PcmPipeline& p) : pipe(p) {}
  sr::PcmPipeline& pipe;
  std::atomic<bool> stop{false};
  std::atomic<uint64_t> frames{0};
  std::atomic<uint64_t> voiced{0};
  std::atomic<int> peak{0};  // loudest sample seen since the test last reset it
  std::thread th;

  void start() {
    th = std::thread([this]() {
      std::vector<int16_t> buf(1024 * 2);
      while (!stop.load()) {
        const size_t n = pipe.pullAvailable(buf.data(), 1024);
        if (n == 0) {
          std::this_thread::sleep_for(2ms);
          continue;
        }
        frames.fetch_add(n);
        uint64_t v = 0;
        int p = 0;
        for (size_t i = 0; i < n; ++i) {
          if (buf[i * 2] != 0 || buf[i * 2 + 1] != 0) ++v;
          for (int ch = 0; ch < 2; ++ch) {
            const int s = buf[i * 2 + static_cast<size_t>(ch)];
            const int a = s < 0 ? -s : s;
            if (a > p) p = a;
          }
        }
        voiced.fetch_add(v);
        int cur = peak.load();
        while (p > cur && !peak.compare_exchange_weak(cur, p)) {
        }
      }
    });
  }
  void shutdown() {
    stop.store(true);
    if (th.joinable()) th.join();
  }
};

// Loopback stand-in for the sender's DACP service: records each GET /ctrl-int/1/<cmd> with its
// Active-Remote header and answers 204. One request per connection, as DacpClient sends them.
class MockDacp {
 public:
  struct Hit {
    std::string cmd;
    std::string remote;
  };

  MockDacp() {
    listenFd_ = ::socket(AF_INET, SOCK_STREAM, 0);
    assert(listenFd_ >= 0);
    sockaddr_in a{};
    a.sin_family = AF_INET;
    a.sin_port = 0;
    ::inet_pton(AF_INET, "127.0.0.1", &a.sin_addr);
    assert(::bind(listenFd_, reinterpret_cast<sockaddr*>(&a), sizeof a) == 0);
    assert(::listen(listenFd_, 8) == 0);
    sockaddr_in got{};
    socklen_t gl = sizeof got;
    assert(::getsockname(listenFd_, reinterpret_cast<sockaddr*>(&got), &gl) == 0);
    port_ = ntohs(got.sin_port);
    thread_ = std::thread([this] { serve(); });
  }
  ~MockDacp() {
    stop_.store(true);
    if (thread_.joinable()) thread_.join();
    ::close(listenFd_);
  }
  MockDacp(const MockDacp&) = delete;
  MockDacp& operator=(const MockDacp&) = delete;

  uint16_t port() const { return port_; }
  std::vector<Hit> hits() {
    std::lock_guard<std::mutex> lk(mu_);
    return hits_;
  }
  size_t count() {
    std::lock_guard<std::mutex> lk(mu_);
    return hits_.size();
  }

 private:
  void serve() {
    while (!stop_.load()) {
      pollfd p{};
      p.fd = listenFd_;
      p.events = POLLIN;
      if (::poll(&p, 1, 20) <= 0) continue;
      const int c = ::accept(listenFd_, nullptr, nullptr);
      if (c < 0) continue;
      timeval tv{};
      tv.tv_sec = 2;
      ::setsockopt(c, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);
      std::string req;
      char buf[512];
      while (req.find("\r\n\r\n") == std::string::npos && req.size() < 8192) {
        const ssize_t n = ::recv(c, buf, sizeof buf, 0);
        if (n <= 0) break;
        req.append(buf, static_cast<size_t>(n));
      }
      Hit h;
      const std::string get = "GET /ctrl-int/1/";
      if (req.compare(0, get.size(), get) == 0) {
        const size_t end = req.find(' ', get.size());
        if (end != std::string::npos) h.cmd = req.substr(get.size(), end - get.size());
      }
      const std::string key = "\r\nActive-Remote: ";
      const size_t kp = req.find(key);
      if (kp != std::string::npos) {
        const size_t start = kp + key.size();
        h.remote = req.substr(start, req.find("\r\n", start) - start);
      }
      {
        std::lock_guard<std::mutex> lk(mu_);
        hits_.push_back(h);
      }
      const char* resp = "HTTP/1.1 204 No Content\r\nConnection: close\r\n\r\n";
      (void)::send(c, resp, std::strlen(resp), 0);
      ::close(c);
    }
  }

  int listenFd_ = -1;
  uint16_t port_ = 0;
  std::atomic<bool> stop_{false};
  std::mutex mu_;
  std::vector<Hit> hits_;
  std::thread thread_;
};

// DACP remote control end to end: the sender's DACP-ID and Active-Remote (sent with its ANNOUNCE)
// make the source skippable, next / previous / pause / play reach the sender's control service
// with its Active-Remote, and TEARDOWN ends it: canSkip drops and no command is sent any more.
static void testDacpLoopback(TestRng& rng) {
  MockDacp mock;
  sr::PcmPipeline pipe(48000, {48000, 2});  // no audio in this test
  sr::AirPlayConfig cfg;
  cfg.friendlyName = "Test Radio DACP";
  cfg.bindAddress = "127.0.0.1";
  cfg.rtspPort = 0;
  cfg.advertiseMdns = false;  // the port comes from the override, not from mDNS
  cfg.dacpPortOverride = mock.port();
  sr::AirPlaySource src(cfg, pipe, [](const sr::AirPlayStatus&) {});
  assert(src.start());
  const uint16_t port = src.boundPort();
  assert(!src.status().canSkip);

  int c = connectTcp(port);
  std::string r = request(c, "OPTIONS", 1);
  assert(statusOf(r) == 200);
  assert(!src.status().canSkip);  // no session, so no skip

  const std::string rsaB64 = encryptAesKeyB64(kAesKey, rng);
  const std::string ivB64 = ap::base64Encode(kAesIv, 16);
  r = request(c, "ANNOUNCE", 2,
              "Content-Type: application/sdp\r\nDACP-ID: ABC123\r\nActive-Remote: 123456789\r\n",
              sdpBody(rsaB64, ivB64));
  assert(statusOf(r) == 200);
  assert(waitFor([&]() { return src.status().canSkip; }));
  assert(src.status().connected);

  // The wheel's skip and pause reach the sender, in order, each with its Active-Remote.
  src.next();
  src.previous();
  src.setPaused(true);
  src.setPaused(false);
  assert(waitFor([&]() { return mock.count() == 4; }));
  const std::vector<MockDacp::Hit> hits = mock.hits();
  assert(hits.size() == 4);
  assert(hits[0].cmd == "nextitem");
  assert(hits[1].cmd == "previtem");
  assert(hits[2].cmd == "pause");
  assert(hits[3].cmd == "play");
  for (const MockDacp::Hit& h : hits) assert(h.remote == "123456789");

  // TEARDOWN ends the session: no more Skip, and no command goes out.
  r = request(c, "TEARDOWN", 3);
  assert(statusOf(r) == 200);
  ::close(c);
  assert(waitFor([&]() { return !src.status().canSkip; }));
  src.next();
  src.setPaused(true);
  std::this_thread::sleep_for(300ms);
  assert(mock.count() == 4);

  src.stop();
}

}  // namespace

int main() {
  ::signal(SIGPIPE, SIG_IGN);
  TestRng rng;
  testDacpLoopback(rng);

  sr::PcmPipeline pipe(48000, {48000, 2});
  Consumer consumer(pipe);
  consumer.start();

  std::atomic<int> statusCalls{0};
  std::atomic<int> coverCalls{0};
  std::atomic<size_t> coverLast{0};

  sr::AirPlayConfig cfg;
  cfg.friendlyName = "Test Radio";
  cfg.bindAddress = "127.0.0.1";
  cfg.rtspPort = 0;
  cfg.advertiseMdns = false;
  cfg.jitterTargetPackets = 2;
  sr::AirPlaySource src(cfg, pipe,
                        [&](const sr::AirPlayStatus&) { ++statusCalls; },
                        [&](const std::vector<uint8_t>& rgba) {
                          coverLast.store(rgba.size());
                          ++coverCalls;
                        });

  const bool started = src.start();
  assert(started);
  assert(src.boundPort() != 0);
  assert(src.localIp() == "127.0.0.1");
  const bool startedAgain = src.start();  // double start is a no-op
  assert(startedAgain);
  src.setActive(true);
  assert(src.isActive());
  const uint16_t port = src.boundPort();

  // OPTIONS.
  int c = connectTcp(port);
  std::string r = request(c, "OPTIONS", 1);
  assert(statusOf(r) == 200);

  // Encrypted ANNOUNCE.
  const std::string rsaB64 = encryptAesKeyB64(kAesKey, rng);
  const std::string ivB64 = ap::base64Encode(kAesIv, 16);
  r = request(c, "ANNOUNCE", 2, "Content-Type: application/sdp\r\n", sdpBody(rsaB64, ivB64));
  assert(statusOf(r) == 200);

  // SETUP: the client's control and timing ports are our own loopback sockets.
  uint16_t clientControl = 0;
  uint16_t clientTiming = 0;
  uint16_t senderPort = 0;
  const int ctlFd = udpSocket(clientControl);
  const int tmgFd = udpSocket(clientTiming);
  const int sendFd = udpSocket(senderPort);
  r = request(c, "SETUP", 3,
              "Transport: RTP/AVP/UDP;unicast;mode=record;control_port=" + std::to_string(clientControl) +
                  ";timing_port=" + std::to_string(clientTiming) + "\r\n");
  assert(statusOf(r) == 200);
  const std::string transport = headerOf(r, "Transport");
  const uint16_t serverAudio = portParam(transport, "server_port=");
  const uint16_t serverControl = portParam(transport, "control_port=");
  const uint16_t serverTiming = portParam(transport, "timing_port=");
  assert(serverAudio != 0 && serverControl != 0 && serverTiming != 0);

  // RECORD from sequence 100.
  r = request(c, "RECORD", 4, "RTP-Info: seq=100;rtptime=0\r\n");
  assert(statusOf(r) == 200);
  assert(src.status().playing == true);
  // RECORD requests a pipeline flush, and PcmPipeline::pushInput drops audio
  // while that flush is pending; the consumer clears it on its next pull
  // (see the pt97 section below). The timing, volume, metadata and cover
  // exchanges before the first audio burst usually mask this, but on a slow
  // contended runner the consumer may not pull until the burst is sent, and
  // the popped packets are then dropped for good. Wait for a pull that
  // certainly postdates the flush instead: samples start at least 10 ms
  // after RECORD returned, so a pull reported as at most 2 ms old (3 ms with
  // truncation) happened well after the flush was set.
  std::this_thread::sleep_for(10ms);
  assert(waitFor([&]() { return pipe.msSinceLastPull() <= 2; }, 10000));

  // Timing: a request gets a 32-byte reply (pt 83) with non-zero NTP times.
  // Reply bytes 8..15 (originate) must echo the request transmit timestamp
  // at bytes 24..31, not the reference timestamp at bytes 8..15.
  {
    uint8_t req[32] = {};
    req[0] = 0x80;
    req[1] = 0xD2;  // pt 82 with marker
    req[3] = 7;
    const uint8_t txTs[8] = {0x11, 0x22, 0x33, 0x44, 0x55, 0x66, 0x77, 0x88};
    for (size_t i = 0; i < 8; ++i) {
      req[8 + i] = 0xAA;         // reference timestamp: must not be echoed
      req[24 + i] = txTs[i];     // transmit timestamp (request field)
    }
    sockaddr_in to{};
    to.sin_family = AF_INET;
    to.sin_port = htons(serverTiming);
    ::inet_pton(AF_INET, "127.0.0.1", &to.sin_addr);
    const ssize_t sent = ::sendto(tmgFd, req, sizeof req, 0, reinterpret_cast<sockaddr*>(&to), sizeof to);
    assert(sent == static_cast<ssize_t>(sizeof req));
    const std::vector<uint8_t> rep = recvDatagram(tmgFd, 2000);
    assert(rep.size() == 32);
    assert(rep[1] == 0xD3);
    assert(std::memcmp(rep.data() + 8, txTs, 8) == 0);  // originate = client transmit ts
    const uint32_t recvSec = (static_cast<uint32_t>(rep[16]) << 24) | (static_cast<uint32_t>(rep[17]) << 16) |
                             (static_cast<uint32_t>(rep[18]) << 8) | static_cast<uint32_t>(rep[19]);
    assert(recvSec != 0);
  }

  // Volume: 0 dB (full gain).
  r = request(c, "SET_PARAMETER", 5, "Content-Type: text/parameters\r\n", "volume: 0\r\n");
  assert(statusOf(r) == 200);

  // DMAP metadata reaches the status.
  r = request(c, "SET_PARAMETER", 6, "Content-Type: application/x-dmap-tagged\r\n",
              dmapBody("Song", "Artist", "Album"));
  assert(statusOf(r) == 200);
  assert(waitFor([&]() { return src.status().title == "Song"; }));
  assert(src.status().artist == "Artist");
  assert(src.status().album == "Album");
  assert(src.status().connected);

  // PNG cover is decoded to the 128x128 icon size.
  const std::vector<uint8_t> png = makeTinyPng();
  r = request(c, "SET_PARAMETER", 7, "Content-Type: image/png\r\n", dataOf(png));
  assert(statusOf(r) == 200);
  assert(waitFor([&]() { return coverLast.load() == sr::kIconBytes; }));
  assert(src.cover().size() == sr::kIconBytes);

  // Audio: sequences 100..104, the first encrypted verbatim ALAC packets.
  for (uint16_t seq = 100; seq <= 104; ++seq) sendLoopback(sendFd, audioPacket(seq), serverAudio);
  assert(waitFor([&]() { return consumer.voiced.load() > 0; }, 10000));

  // Resend: skip 105, send 106. The source must request 105 on our control port.
  sendLoopback(sendFd, audioPacket(106), serverAudio);
  {
    const std::vector<uint8_t> req = recvDatagram(ctlFd, 2000);
    assert(req.size() == 8);
    assert(req[0] == 0x80 && req[1] == 0xD5);  // resend request (pt 85)
    assert(((static_cast<uint16_t>(req[4]) << 8) | req[5]) == 105);
    assert(((static_cast<uint16_t>(req[6]) << 8) | req[7]) == 1);
    // Resend reply (pt 86): 4-byte header, then the original RTP packet for 105.
    std::vector<uint8_t> reply = {0x80, 0xD6, 0x00, 0x01};
    const std::vector<uint8_t> pkt105 = audioPacket(105);
    reply.insert(reply.end(), pkt105.begin(), pkt105.end());
    sendLoopback(sendFd, reply, serverControl);
  }
  for (uint16_t seq = 107; seq <= 109; ++seq) sendLoopback(sendFd, audioPacket(seq), serverAudio);
  std::this_thread::sleep_for(200ms);

  // Gating: inactive drops decoded audio, reactivation resumes it.
  src.setActive(false);
  std::this_thread::sleep_for(200ms);
  const uint64_t inactive0 = consumer.frames.load();
  for (uint16_t seq = 110; seq <= 119; ++seq) sendLoopback(sendFd, audioPacket(seq), serverAudio);
  std::this_thread::sleep_for(400ms);
  assert(consumer.frames.load() == inactive0);
  src.setActive(true);
  for (uint16_t seq = 120; seq <= 124; ++seq) sendLoopback(sendFd, audioPacket(seq), serverAudio);
  assert(waitFor([&]() { return consumer.frames.load() > inactive0; }));

  // Gating: local pause holds the PCM push, resume restores it.
  src.setPaused(true);
  assert(src.status().paused);
  std::this_thread::sleep_for(200ms);
  const uint64_t paused0 = consumer.frames.load();
  for (uint16_t seq = 125; seq <= 129; ++seq) sendLoopback(sendFd, audioPacket(seq), serverAudio);
  std::this_thread::sleep_for(400ms);
  assert(consumer.frames.load() == paused0);
  src.setPaused(false);
  assert(!src.status().paused);
  for (uint16_t seq = 130; seq <= 134; ++seq) sendLoopback(sendFd, audioPacket(seq), serverAudio);
  assert(waitFor([&]() { return consumer.frames.load() > paused0; }));

  // FLUSH to sequence 200: the pipeline drops its queue, playback resumes from 200.
  r = request(c, "FLUSH", 8, "RTP-Info: seq=200;rtptime=12800\r\n");
  assert(statusOf(r) == 200);
  std::this_thread::sleep_for(200ms);
  const uint64_t flushed0 = consumer.frames.load();
  for (uint16_t seq = 200; seq <= 204; ++seq) sendLoopback(sendFd, audioPacket(seq), serverAudio);
  assert(waitFor([&]() { return consumer.frames.load() > flushed0; }));

  // Fixed unity volume: the sender's SET_PARAMETER volume is ignored, so
  // -30 dB does not attenuate and -144 dB (mute) does not silence the PCM.
  // The tone is emitted at amplitude 6000; -30 dB would peak near 190.
  {
    std::this_thread::sleep_for(400ms);  // drain the FLUSH burst before resetting
    consumer.peak.store(0);
    uint64_t volVoiced0 = consumer.voiced.load();
    r = request(c, "SET_PARAMETER", 9, "Content-Type: text/parameters\r\n", "volume: -30.0\r\n");
    assert(statusOf(r) == 200);
    for (uint16_t seq = 205; seq <= 209; ++seq) sendLoopback(sendFd, audioPacket(seq), serverAudio);
    assert(waitFor([&]() { return consumer.voiced.load() > volVoiced0; }));
    assert(consumer.peak.load() > 3000);

    std::this_thread::sleep_for(400ms);  // drain before resetting again
    consumer.peak.store(0);
    volVoiced0 = consumer.voiced.load();
    r = request(c, "SET_PARAMETER", 10, "Content-Type: text/parameters\r\n", "volume: -144.0\r\n");
    assert(statusOf(r) == 200);
    for (uint16_t seq = 210; seq <= 214; ++seq) sendLoopback(sendFd, audioPacket(seq), serverAudio);
    assert(waitFor([&]() { return consumer.voiced.load() > volVoiced0; }));
    assert(consumer.peak.load() > 3000);
  }

  // TEARDOWN: 200 with Connection: close, then the server closes the socket.
  r = request(c, "TEARDOWN", 11);
  assert(statusOf(r) == 200);
  assert(r.find("Connection: close") != std::string::npos);
  char tmp[16];
  const ssize_t eofAfterTeardown = ::recv(c, tmp, sizeof tmp, 0);
  assert(eofAfterTeardown == 0);
  ::close(c);
  assert(waitFor([&]() { return !src.status().connected; }));
  assert(!src.status().playing);

  // Dynamic payload type: a second session announcing pt 97 (not the usual
  // 96) must be accepted, so audio only flows if the SDP type is honoured.
  {
    // The gating sections above restore both flags, but re-assert them so
    // this session never depends on that balance.
    src.setActive(true);
    src.setPaused(false);
    assert(src.isActive());
    assert(!src.status().paused);
    int c3 = connectTcp(port);
    r = request(c3, "OPTIONS", 1);
    assert(statusOf(r) == 200);
    r = request(c3, "ANNOUNCE", 2, "Content-Type: application/sdp\r\n", sdpBody(rsaB64, ivB64, 97));
    assert(statusOf(r) == 200);
    r = request(c3, "SETUP", 3,
                "Transport: RTP/AVP/UDP;unicast;mode=record;control_port=" +
                    std::to_string(clientControl) + ";timing_port=" + std::to_string(clientTiming) +
                    "\r\n");
    assert(statusOf(r) == 200);
    const std::string transport97 = headerOf(r, "Transport");
    const uint16_t serverAudio97 = portParam(transport97, "server_port=");
    assert(serverAudio97 != 0);
    r = request(c3, "RECORD", 4, "RTP-Info: seq=300;rtptime=19200\r\n");
    assert(statusOf(r) == 200);
    assert(src.status().playing);
    // RECORD requests a pipeline flush, and PcmPipeline::pushInput drops
    // audio while that flush is pending. The consumer clears it on its next
    // pull (every 2 ms), but this section sends audio immediately -- unlike
    // the first session, whose timing/volume/metadata exchanges masked the
    // race -- so the whole burst could be dropped before the consumer woke.
    // Settle first (as the FLUSH section does), then take the baseline.
    std::this_thread::sleep_for(200ms);
    const uint64_t pt97Frames0 = consumer.frames.load();
    for (uint16_t seq = 300; seq <= 304; ++seq) {
      sendLoopback(sendFd, audioPacket(seq, 97), serverAudio97);
    }
    assert(waitFor([&]() { return consumer.frames.load() > pt97Frames0; }));
    r = request(c3, "TEARDOWN", 5);
    assert(statusOf(r) == 200);
    ::close(c3);
    assert(waitFor([&]() { return !src.status().connected; }));
  }

  // A pause outlives its sender: paused_ stays set across ANNOUNCE, SETUP and RECORD of a new
  // sender, no audio plays under it, and only setPaused(false) lets it through.
  {
    src.setActive(true);
    src.setPaused(true);
    assert(src.status().paused);
    int c4 = connectTcp(port);
    r = request(c4, "OPTIONS", 1);
    assert(statusOf(r) == 200);
    r = request(c4, "ANNOUNCE", 2, "Content-Type: application/sdp\r\n", sdpBody(rsaB64, ivB64));
    assert(statusOf(r) == 200);
    assert(src.status().paused);
    r = request(c4, "SETUP", 3,
                "Transport: RTP/AVP/UDP;unicast;mode=record;control_port=" + std::to_string(clientControl) +
                    ";timing_port=" + std::to_string(clientTiming) + "\r\n");
    assert(statusOf(r) == 200);
    const uint16_t serverAudio4 = portParam(headerOf(r, "Transport"), "server_port=");
    assert(serverAudio4 != 0);
    r = request(c4, "RECORD", 4, "RTP-Info: seq=400;rtptime=25600\r\n");
    assert(statusOf(r) == 200);
    assert(src.status().playing && src.status().paused);  // RECORD does not resume playback
    std::this_thread::sleep_for(200ms);
    const uint64_t paused4 = consumer.frames.load();
    for (uint16_t seq = 400; seq <= 404; ++seq) sendLoopback(sendFd, audioPacket(seq), serverAudio4);
    std::this_thread::sleep_for(400ms);
    assert(consumer.frames.load() == paused4);  // nothing plays under the pause
    src.setPaused(false);
    assert(!src.status().paused);
    for (uint16_t seq = 405; seq <= 409; ++seq) sendLoopback(sendFd, audioPacket(seq), serverAudio4);
    assert(waitFor([&]() { return consumer.frames.load() > paused4; }));
    r = request(c4, "TEARDOWN", 5);
    assert(statusOf(r) == 200);
    ::close(c4);
    assert(waitFor([&]() { return !src.status().connected; }));
  }

  // Supersede: a second client takes over from a stale first one.
  int c1 = connectTcp(port);
  r = request(c1, "OPTIONS", 1);
  assert(statusOf(r) == 200);
  int c2 = connectTcp(port);
  r = request(c2, "OPTIONS", 1);
  assert(statusOf(r) == 200);
  const ssize_t staleEof = ::recv(c1, tmp, sizeof tmp, 0);  // the stale client was closed
  assert(staleEof == 0);
  ::close(c1);

  // stop() with c2 still connected: fast, with every thread joined.
  const auto t0 = std::chrono::steady_clock::now();
  src.stop();
  const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t0).count();
  assert(ms < 600);
  src.stop();  // idempotent
  ::close(c2);

  ::close(ctlFd);
  ::close(tmgFd);
  ::close(sendFd);
  consumer.shutdown();
  assert(consumer.voiced.load() > 0);
  std::printf("airplay_source_test: all passed (stop in %lld ms)\n", static_cast<long long>(ms));
  return 0;
}
