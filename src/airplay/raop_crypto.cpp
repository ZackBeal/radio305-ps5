// SPDX-License-Identifier: GPL-3.0-or-later
#include "airplay/raop_crypto.hpp"

#include <mbedtls/aes.h>
#include <mbedtls/base64.h>
#include <mbedtls/ctr_drbg.h>
#include <mbedtls/entropy.h>
#include <mbedtls/pk.h>
#include <mbedtls/platform_util.h>
#include <mbedtls/rsa.h>

#include <array>
#include <cerrno>
#include <cstdlib>
#include <cstring>
#include <utility>
#if defined(__linux__)
#include <sys/random.h>
#include <sys/types.h>
#endif

namespace sr::airplay {
namespace {

constexpr size_t kMaxRsaBytes = 512;  // covers moduli up to 4096 bits
constexpr size_t kChallengeMax = 16;
constexpr size_t kMacLen = 6;
constexpr size_t kApplePayloadLen = 32;

// The OS random source (getrandom on Linux, arc4random_buf elsewhere), the
// same source src/net/tls.cpp seeds from.
int osEntropy(void*, unsigned char* out, size_t len, size_t* olen) {
#if defined(__linux__)
  size_t got = 0;
  while (got < len) {
    const ssize_t r = getrandom(out + got, len - got, 0);
    if (r < 0 && errno == EINTR) continue;
    if (r <= 0) return MBEDTLS_ERR_ENTROPY_SOURCE_FAILED;
    got += size_t(r);
  }
#else
  arc4random_buf(out, len);
#endif
  *olen = len;
  return 0;
}

// One CTR_DRBG per operation: the RSA blinding and the PKCS#1 padding need an
// RNG, and a per-call instance keeps these functions thread-safe with no
// shared state. Operations are rare (one per RTSP handshake).
class Drbg {
 public:
  Drbg() {
    mbedtls_entropy_init(&entropy_);
    mbedtls_ctr_drbg_init(&ctr_);
    static const unsigned char pers[] = "radio305-raop";
    ready = mbedtls_entropy_add_source(&entropy_, osEntropy, nullptr, 32,
                                       MBEDTLS_ENTROPY_SOURCE_STRONG) == 0 &&
            mbedtls_ctr_drbg_seed(&ctr_, mbedtls_entropy_func, &entropy_, pers, sizeof pers - 1) == 0;
  }
  ~Drbg() {
    mbedtls_ctr_drbg_free(&ctr_);
    mbedtls_entropy_free(&entropy_);
  }
  Drbg(const Drbg&) = delete;
  Drbg& operator=(const Drbg&) = delete;

  bool ready = false;
  mbedtls_ctr_drbg_context ctr_;

 private:
  mbedtls_entropy_context entropy_;
};

// A parsed RSA private key (PEM, PKCS#1 or PKCS#8). The PEM buffer must include
// its terminating NUL, so the length is strlen + 1. kRaopPrivateKeyPem holds
// an embedded NUL after the END line, and strlen stops at it, so that works.
class RsaKey {
 public:
  RsaKey() { mbedtls_pk_init(&pk); }
  ~RsaKey() { mbedtls_pk_free(&pk); }
  RsaKey(const RsaKey&) = delete;
  RsaKey& operator=(const RsaKey&) = delete;

  bool load(const char* pem, Drbg& rng) {
    if (!pem || !rng.ready) return false;
    const int rc = mbedtls_pk_parse_key(&pk, reinterpret_cast<const unsigned char*>(pem),
                                        std::strlen(pem) + 1, nullptr, 0, mbedtls_ctr_drbg_random,
                                        &rng.ctr_);
    return rc == 0 && mbedtls_pk_get_type(&pk) == MBEDTLS_PK_RSA;
  }

  mbedtls_pk_context pk;
};

bool isBase64Space(char c) {
  return c == ' ' || c == '\t' || c == '\r' || c == '\n' || c == '\v' || c == '\f';
}

}  // namespace

bool base64Decode(std::string_view in, std::vector<uint8_t>& out) {
  out.clear();
  std::string s;
  s.reserve(in.size() + 3);
  for (const char c : in) {
    if (!isBase64Space(c)) s.push_back(c);
  }
  // Trailing '=' is padding. If any is present, the padded text must be a
  // whole number of 4-character groups; at most two '=' are allowed.
  size_t pad = 0;
  while (pad < s.size() && s[s.size() - 1 - pad] == '=') ++pad;
  if (pad > 2) return false;
  if (pad != 0 && s.size() % 4 != 0) return false;
  s.resize(s.size() - pad);
  if (s.find('=') != std::string::npos) return false;  // '=' only at the very end
  if (s.size() % 4 == 1) return false;                  // one digit cannot encode a byte
  s.append((4 - s.size() % 4) % 4, '=');                 // mbedTLS wants whole groups
  if (s.empty()) return true;

  std::vector<uint8_t> buf(s.size() / 4 * 3);
  size_t olen = 0;
  if (mbedtls_base64_decode(buf.data(), buf.size(), &olen,
                            reinterpret_cast<const unsigned char*>(s.data()), s.size()) != 0) {
    return false;
  }
  buf.resize(olen);
  out = std::move(buf);
  return true;
}

std::string base64Encode(const uint8_t* data, size_t len, bool withPadding) {
  if (!data || len == 0) return {};
  // mbedTLS needs one spare byte for its terminating NUL.
  std::vector<unsigned char> buf(4 * ((len + 2) / 3) + 1);
  size_t olen = 0;
  if (mbedtls_base64_encode(buf.data(), buf.size(), &olen, data, len) != 0) return {};
  std::string s(reinterpret_cast<const char*>(buf.data()), olen);
  if (!withPadding) {
    while (!s.empty() && s.back() == '=') s.pop_back();
  }
  return s;
}

bool signAppleChallenge(std::string_view challengeB64, const uint8_t* ipBytes, size_t ipLen,
                        const uint8_t mac[6], std::string& outResponseB64,
                        const char* privateKeyPem) {
  outResponseB64.clear();
  if (!ipBytes || !mac || (ipLen != 4 && ipLen != 16)) return false;

  std::vector<uint8_t> challenge;
  if (!base64Decode(challengeB64, challenge) || challenge.empty() ||
      challenge.size() > kChallengeMax) {
    return false;
  }
  if (challenge.size() + ipLen + kMacLen > kApplePayloadLen) return false;

  std::array<uint8_t, kApplePayloadLen> payload{};  // zero padding after the mac
  size_t off = 0;
  std::memcpy(payload.data() + off, challenge.data(), challenge.size());
  off += challenge.size();
  std::memcpy(payload.data() + off, ipBytes, ipLen);
  off += ipLen;
  std::memcpy(payload.data() + off, mac, kMacLen);

  Drbg rng;
  RsaKey key;
  if (!key.load(privateKeyPem, rng)) return false;
  if (mbedtls_pk_get_len(&key.pk) > kMaxRsaBytes) return false;

  std::array<unsigned char, kMaxRsaBytes> sig{};
  size_t sigLen = 0;
  const int rc = mbedtls_pk_sign(&key.pk, MBEDTLS_MD_NONE, payload.data(), payload.size(),
                                 sig.data(), sig.size(), &sigLen, mbedtls_ctr_drbg_random,
                                 &rng.ctr_);
  if (rc != 0 || sigLen == 0) return false;
  outResponseB64 = base64Encode(sig.data(), sigLen, false);
  return true;
}

bool decryptRsaAesKey(std::string_view rsaaeskeyB64, uint8_t outKey[16], const char* privateKeyPem) {
  if (!outKey) return false;
  std::vector<uint8_t> ciphertext;
  if (!base64Decode(rsaaeskeyB64, ciphertext)) return false;

  Drbg rng;
  RsaKey key;
  if (!key.load(privateKeyPem, rng)) return false;
  mbedtls_rsa_context* rsa = mbedtls_pk_rsa(key.pk);
  if (!rsa || mbedtls_rsa_set_padding(rsa, MBEDTLS_RSA_PKCS_V21, MBEDTLS_MD_SHA1) != 0) {
    return false;
  }
  // The OAEP call reads exactly the modulus length, so anything else is refused
  // before it can read past the input.
  const size_t modulusLen = mbedtls_rsa_get_len(rsa);
  if (modulusLen > kMaxRsaBytes || ciphertext.size() != modulusLen) return false;

  std::array<unsigned char, kMaxRsaBytes> plain{};
  size_t olen = 0;
  const int rc = mbedtls_rsa_rsaes_oaep_decrypt(rsa, mbedtls_ctr_drbg_random, &rng.ctr_, nullptr, 0,
                                                &olen, ciphertext.data(), plain.data(), plain.size());
  const bool ok = rc == 0 && olen == 16;
  if (ok) std::memcpy(outKey, plain.data(), 16);
  mbedtls_platform_zeroize(plain.data(), plain.size());
  return ok;
}

bool parseAesIv(std::string_view aesivB64, uint8_t outIv[16]) {
  if (!outIv) return false;
  std::vector<uint8_t> iv;
  if (!base64Decode(aesivB64, iv) || iv.size() != 16) return false;
  std::memcpy(outIv, iv.data(), 16);
  return true;
}

bool decryptAudioPacket(const uint8_t key[16], const uint8_t iv[16], const uint8_t* in,
                        size_t len, uint8_t* out) {
  if (!key || !iv || (len != 0 && (!in || !out))) return false;
  if (len == 0) return true;

  const size_t full = len - len % 16;
  if (full != 0) {
    mbedtls_aes_context aes;
    mbedtls_aes_init(&aes);
    uint8_t chain[16];
    std::memcpy(chain, iv, 16);  // the caller's IV is not updated
    int rc = mbedtls_aes_setkey_dec(&aes, key, 128);
    if (rc == 0) rc = mbedtls_aes_crypt_cbc(&aes, MBEDTLS_AES_DECRYPT, full, chain, in, out);
    mbedtls_aes_free(&aes);
    mbedtls_platform_zeroize(chain, sizeof chain);
    if (rc != 0) return false;
  }
  const size_t tail = len - full;
  if (tail != 0 && in != out) std::memcpy(out + full, in + full, tail);
  return true;
}

}  // namespace sr::airplay
