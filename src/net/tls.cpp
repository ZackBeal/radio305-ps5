// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 ZackBeal
#include "tls.hpp"

#ifdef SR_WITH_TLS
#include <mbedtls/ctr_drbg.h>
#include <mbedtls/entropy.h>
#include <mbedtls/error.h>
#include <mbedtls/ssl.h>
#include <mbedtls/x509_crt.h>
#include <psa/crypto.h>
#include <sys/socket.h>

#include <cerrno>
#include <cstdlib>
#include <mutex>
#if defined(__linux__)
#include <sys/random.h>
#endif
#endif

namespace sr::net::tls {

#ifdef SR_WITH_TLS
namespace {
// The OS's random source (arc4random_buf on the console and BSDs, getrandom elsewhere).
int osEntropy(void*, unsigned char* out, size_t len, size_t* olen) {
#if defined(__linux__)
  size_t got = 0;
  while (got < len) {
    const ssize_t r = getrandom(out + got, len - got, 0);
    if (r <= 0) return MBEDTLS_ERR_ENTROPY_SOURCE_FAILED;
    got += size_t(r);
  }
#else
  arc4random_buf(out, len);
#endif
  *olen = len;
  return 0;
}
int sendCb(void* ctx, const unsigned char* b, size_t n) {
  const ssize_t w = ::send(*static_cast<int*>(ctx), b, n, MSG_NOSIGNAL);
  if (w >= 0) return int(w);
  return errno == EAGAIN || errno == EWOULDBLOCK ? MBEDTLS_ERR_SSL_TIMEOUT : MBEDTLS_ERR_SSL_INTERNAL_ERROR;
}
int recvCb(void* ctx, unsigned char* b, size_t n) {
  const ssize_t r = ::recv(*static_cast<int*>(ctx), b, n, 0);
  if (r >= 0) return int(r);
  return errno == EAGAIN || errno == EWOULDBLOCK ? MBEDTLS_ERR_SSL_TIMEOUT : MBEDTLS_ERR_SSL_INTERNAL_ERROR;
}
std::string err(const char* what, int rc) {
  char b[128] = {};
  mbedtls_strerror(rc, b, sizeof b);
  return std::string(what) + ": " + b;
}

// The shared, read-only parts: random generator and CA chain (parsed once per bundle path).
struct Shared {
  std::mutex mu;  // exchange() runs one at a time (art threads only; nothing is in a hurry)
  bool ready = false;
  std::string caPath, why;
  mbedtls_entropy_context* entropy = nullptr;
  mbedtls_ctr_drbg_context* drbg = nullptr;
  mbedtls_x509_crt* ca = nullptr;
  static void freeCtx(mbedtls_x509_crt* c, mbedtls_ctr_drbg_context* d, mbedtls_entropy_context* e) {
    if (c) mbedtls_x509_crt_free(c);
    if (d) mbedtls_ctr_drbg_free(d);
    if (e) mbedtls_entropy_free(e);
    delete c;
    delete d;
    delete e;
  }
  ~Shared() { freeCtx(ca, drbg, entropy); }
  bool init(const std::string& path) {
    if (ready && path == caPath) return true;
    mbedtls_entropy_context* newEntropy = new mbedtls_entropy_context{};
    mbedtls_ctr_drbg_context* newDrbg = new mbedtls_ctr_drbg_context{};
    mbedtls_x509_crt* newCa = new mbedtls_x509_crt{};
    mbedtls_entropy_init(newEntropy);
    mbedtls_ctr_drbg_init(newDrbg);
    mbedtls_x509_crt_init(newCa);
    const auto fail = [&](const std::string& w) {
      freeCtx(newCa, newDrbg, newEntropy);
      ready = false;
      why = w;
      return false;
    };
    if (psa_crypto_init() != PSA_SUCCESS) return fail("psa_crypto_init failed");
    mbedtls_entropy_add_source(newEntropy, osEntropy, nullptr, 32, MBEDTLS_ENTROPY_SOURCE_STRONG);
    static const unsigned char pers[] = "radio305";
    if (const int rc = mbedtls_ctr_drbg_seed(newDrbg, mbedtls_entropy_func, newEntropy, pers, sizeof pers - 1))
      return fail(err("random generator", rc));
    const int rc = mbedtls_x509_crt_parse_file(newCa, path.c_str());
    if (rc < 0 || !newCa->version) return fail(err(("CA bundle " + path).c_str(), rc));
    freeCtx(ca, drbg, entropy);
    entropy = newEntropy;
    drbg = newDrbg;
    ca = newCa;
    caPath = path;
    ready = true;
    return true;
  }
};
Shared& shared() {
  static Shared s;
  return s;
}
}  // namespace

bool exchange(int fd, const std::string& host, const std::string& caFile, const std::string& request,
              std::vector<uint8_t>& reply, std::string& why) {
  Shared& s = shared();
  std::lock_guard<std::mutex> l(s.mu);
  if (!s.init(caFile)) return why = s.why, false;
  mbedtls_ssl_config conf;
  mbedtls_ssl_context ssl;
  mbedtls_ssl_config_init(&conf);
  mbedtls_ssl_init(&ssl);
  bool ok = false;
  int rc = mbedtls_ssl_config_defaults(&conf, MBEDTLS_SSL_IS_CLIENT, MBEDTLS_SSL_TRANSPORT_STREAM, MBEDTLS_SSL_PRESET_DEFAULT);
  if (!rc) {
    mbedtls_ssl_conf_authmode(&conf, MBEDTLS_SSL_VERIFY_REQUIRED);
    mbedtls_ssl_conf_ca_chain(&conf, s.ca, nullptr);
    mbedtls_ssl_conf_rng(&conf, mbedtls_ctr_drbg_random, s.drbg);
    rc = mbedtls_ssl_setup(&ssl, &conf);
  }
  if (!rc) rc = mbedtls_ssl_set_hostname(&ssl, host.c_str());
  int sock = fd;
  if (!rc) {
    mbedtls_ssl_set_bio(&ssl, &sock, sendCb, recvCb, nullptr);
    while ((rc = mbedtls_ssl_handshake(&ssl)) == MBEDTLS_ERR_SSL_WANT_READ || rc == MBEDTLS_ERR_SSL_WANT_WRITE) {
    }
  }
  if (rc) {
    const uint32_t flags = mbedtls_ssl_get_verify_result(&ssl);
    why = host + ": " + err("TLS handshake", rc);
    if (flags && flags != uint32_t(-1)) {
      char vb[256] = {};
      mbedtls_x509_crt_verify_info(vb, sizeof vb, "", flags);
      std::string v = vb;
      for (auto& c : v) c = c == '\n' ? ';' : c;
      why += " (certificate: " + v + ")";
    }
  } else {
    size_t off = 0;
    while (off < request.size()) {
      rc = mbedtls_ssl_write(&ssl, reinterpret_cast<const unsigned char*>(request.data()) + off, request.size() - off);
      if (rc == MBEDTLS_ERR_SSL_WANT_READ || rc == MBEDTLS_ERR_SSL_WANT_WRITE) continue;
      if (rc <= 0) break;
      off += size_t(rc);
    }
    if (off == request.size()) {
      unsigned char buf[16384];
      bool readOk = false;
      for (;;) {
        rc = mbedtls_ssl_read(&ssl, buf, sizeof buf);
        if (rc == MBEDTLS_ERR_SSL_WANT_READ || rc == MBEDTLS_ERR_SSL_WANT_WRITE ||
            rc == MBEDTLS_ERR_SSL_RECEIVED_NEW_SESSION_TICKET)
          continue;
        if (rc > 0) {
          reply.insert(reply.end(), buf, buf + rc);
          if (reply.size() > (8u << 20)) {  // intentional bound on the reply
            readOk = true;
            break;
          }
          continue;
        }
        // Clean end only; a truncated stream (any other error) is not a complete reply.
        readOk = (rc == 0 || rc == MBEDTLS_ERR_SSL_PEER_CLOSE_NOTIFY);
        break;
      }
      ok = readOk && !reply.empty();
      if (!ok) why = host + ": " + err("TLS read", rc);
      mbedtls_ssl_close_notify(&ssl);
    } else {
      why = host + ": " + err("TLS write", rc);
    }
  }
  mbedtls_ssl_free(&ssl);
  mbedtls_ssl_config_free(&conf);
  return ok;
}
#else
bool exchange(int, const std::string& host, const std::string&, const std::string&, std::vector<uint8_t>&, std::string& why) {
  why = host + ": this build has no TLS (SR_WITH_TLS=OFF)";
  return false;
}
#endif

}  // namespace sr::net::tls
