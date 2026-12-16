// SPDX-License-Identifier: GPL-3.0-or-later
#undef NDEBUG
#include <mbedtls/ctr_drbg.h>
#include <mbedtls/entropy.h>
#include <mbedtls/pk.h>
#include <mbedtls/rsa.h>

#include <array>
#include <cassert>
#include <cstdio>
#include <cstring>
#include <stdexcept>
#include <string>
#include <vector>

#include "airplay/raop_crypto.hpp"

namespace ap = sr::airplay;

namespace {

std::vector<uint8_t> fromHex(const char* hex) {
  std::vector<uint8_t> out;
  const std::string s(hex);
  assert(s.size() % 2 == 0);
  for (size_t i = 0; i < s.size(); i += 2) {
    out.push_back(static_cast<uint8_t>(std::stoi(s.substr(i, 2), nullptr, 16)));
  }
  return out;
}

// Deterministic-enough RNG for tests: the platform entropy poll, seeded once.
struct TestRng {
  mbedtls_entropy_context entropy;
  mbedtls_ctr_drbg_context drbg;
  TestRng() {
    mbedtls_entropy_init(&entropy);
    mbedtls_ctr_drbg_init(&drbg);
    static const unsigned char pers[] = "airplay_crypto_test";
    const int rc = mbedtls_ctr_drbg_seed(&drbg, mbedtls_entropy_func, &entropy, pers, sizeof pers - 1);
    assert(rc == 0);
    (void)rc;
  }
  ~TestRng() {
    mbedtls_ctr_drbg_free(&drbg);
    mbedtls_entropy_free(&entropy);
  }
  TestRng(const TestRng&) = delete;
  TestRng& operator=(const TestRng&) = delete;
};

// The published key, parsed for the test's own RSA operations.
struct TestKey {
  mbedtls_pk_context pk;
  TestKey() { mbedtls_pk_init(&pk); }
  ~TestKey() { mbedtls_pk_free(&pk); }
  TestKey(const TestKey&) = delete;
  TestKey& operator=(const TestKey&) = delete;
};

bool loadTestKey(TestKey& key, TestRng& rng) {
  const char* pem = ap::kRaopPrivateKeyPem;
  if (mbedtls_pk_parse_key(&key.pk, reinterpret_cast<const unsigned char*>(pem), std::strlen(pem) + 1,
                           nullptr, 0, mbedtls_ctr_drbg_random, &rng.drbg) != 0) {
    return false;
  }
  return mbedtls_pk_get_type(&key.pk) == MBEDTLS_PK_RSA;
}

void testBase64Encode() {
  const uint8_t f[] = {'f'};
  const uint8_t fo[] = {'f', 'o'};
  const uint8_t foo[] = {'f', 'o', 'o'};
  assert(ap::base64Encode(f, 1) == "Zg");
  assert(ap::base64Encode(f, 1, true) == "Zg==");
  assert(ap::base64Encode(fo, 2) == "Zm8");
  assert(ap::base64Encode(fo, 2, true) == "Zm8=");
  assert(ap::base64Encode(foo, 3) == "Zm9v");
  assert(ap::base64Encode(foo, 3, true) == "Zm9v");
  assert(ap::base64Encode(nullptr, 0) == "");
  assert(ap::base64Encode(nullptr, 0, true) == "");
  std::printf("base64 encode: ok\n");
}

void testBase64DecodePaddedAndUnpadded() {
  std::vector<uint8_t> out;
  assert(ap::base64Decode("Zg==", out) && out == std::vector<uint8_t>({'f'}));
  assert(ap::base64Decode("Zg", out) && out == std::vector<uint8_t>({'f'}));
  assert(ap::base64Decode("Zm8=", out) && out == std::vector<uint8_t>({'f', 'o'}));
  assert(ap::base64Decode("Zm8", out) && out == std::vector<uint8_t>({'f', 'o'}));
  assert(ap::base64Decode("Zm9v", out) && out == std::vector<uint8_t>({'f', 'o', 'o'}));
  // Empty text is valid: zero bytes.
  assert(ap::base64Decode("", out) && out.empty());
  // Whitespace is ignored anywhere: spaces, tabs, CR/LF.
  assert(ap::base64Decode("Zm 9v\n", out) && out == std::vector<uint8_t>({'f', 'o', 'o'}));
  assert(ap::base64Decode(" Zm8\t=\r\n", out) && out == std::vector<uint8_t>({'f', 'o'}));
  assert(ap::base64Decode("Zm9v\r\n", out) && out == std::vector<uint8_t>({'f', 'o', 'o'}));
  std::printf("base64 decode (padded/unpadded/whitespace): ok\n");
}

void testBase64DecodeRejectsInvalid() {
  std::vector<uint8_t> out = {1, 2, 3};
  assert(!ap::base64Decode("Z", out));          // one digit cannot be a byte
  assert(!ap::base64Decode("Zg=", out));        // padding that is not a whole group
  assert(!ap::base64Decode("Zm=v", out));       // '=' in the middle
  assert(!ap::base64Decode("Zg==Zg==", out));   // '=' before the end
  assert(!ap::base64Decode("====", out));       // more than two '='
  assert(!ap::base64Decode("=", out));
  assert(!ap::base64Decode("Zm9v!A", out));     // character outside the alphabet
  assert(!ap::base64Decode("Zm9-", out));       // URL-safe alphabet is not accepted
  std::string bad = "Zm";
  bad.push_back(static_cast<char>(0x80));
  assert(!ap::base64Decode(bad, out));          // non-ASCII byte
  std::printf("base64 decode (invalid input): ok\n");
}

void testBase64RoundTrip() {
  std::vector<uint8_t> data;
  for (size_t n = 0; n < 40; ++n) {
    data.assign(n, 0);
    for (size_t i = 0; i < n; ++i) data[i] = static_cast<uint8_t>(i * 37 + n);
    std::vector<uint8_t> back;
    assert(ap::base64Decode(ap::base64Encode(data.data(), data.size(), false), back) && back == data);
    assert(ap::base64Decode(ap::base64Encode(data.data(), data.size(), true), back) && back == data);
  }
  std::printf("base64 round trip: ok\n");
}

void testAppleChallengeSignature(TestRng& rng) {
  TestKey key;
  assert(loadTestKey(key, rng));
  mbedtls_rsa_context* rsa = mbedtls_pk_rsa(key.pk);
  assert(rsa != nullptr && mbedtls_rsa_get_len(rsa) == 256);

  const std::vector<uint8_t> challenge = {0x00, 0x01, 0x02, 0x03, 0x04, 0x05, 0x06, 0x07,
                                          0x08, 0x09, 0x0a, 0x0b, 0x0c, 0x0d, 0x0e, 0x0f};
  const std::string challengeB64 = ap::base64Encode(challenge.data(), challenge.size());
  assert(challengeB64.size() == 22);  // 16 bytes unpadded
  const uint8_t ip[4] = {192, 168, 1, 50};
  const uint8_t mac[6] = {0x00, 0x11, 0x22, 0x33, 0x44, 0x55};

  std::string resp;
  assert(ap::signAppleChallenge(challengeB64, ip, 4, mac, resp));
  assert(resp.find('=') == std::string::npos);  // the response is unpadded
  std::vector<uint8_t> sig;
  assert(ap::base64Decode(resp, sig));
  assert(sig.size() == 256);

  // The exact 32-byte payload: challenge || ip || mac, then 6 zero bytes.
  std::array<uint8_t, 32> payload{};
  std::memcpy(payload.data(), challenge.data(), 16);
  std::memcpy(payload.data() + 16, ip, 4);
  std::memcpy(payload.data() + 20, mac, 6);

  // Public-key check: the signature's recovered block is 00 01 FF..FF 00 payload.
  std::array<unsigned char, 256> block{};
  assert(mbedtls_rsa_public(rsa, sig.data(), block.data()) == 0);
  constexpr size_t kPadLen = 256 - 3 - 32;  // 221 bytes of 0xFF
  assert(block[0] == 0x00 && block[1] == 0x01);
  for (size_t i = 2; i < 2 + kPadLen; ++i) assert(block[i] == 0xFF);
  assert(block[2 + kPadLen] == 0x00);
  assert(std::memcmp(block.data() + 256 - 32, payload.data(), 32) == 0);

  // The library's own PKCS#1 v1.5 verify agrees, over the 32-byte payload.
  assert(mbedtls_pk_verify(&key.pk, MBEDTLS_MD_NONE, payload.data(), payload.size(), sig.data(),
                           sig.size()) == 0);

  // PKCS#1 v1.5 signing is deterministic (blinding does not change the output).
  std::string again;
  assert(ap::signAppleChallenge(challengeB64, ip, 4, mac, again));
  assert(again == resp);

  // A different MAC gives a different signature.
  const uint8_t otherMac[6] = {0x00, 0x11, 0x22, 0x33, 0x44, 0x56};
  std::string other;
  assert(ap::signAppleChallenge(challengeB64, ip, 4, otherMac, other));
  assert(other != resp);
  std::printf("apple-challenge signature (public-key verify): ok\n");
}

void testAppleChallengeCases() {
  const uint8_t ip4[4] = {10, 0, 0, 7};
  const uint8_t mac[6] = {1, 2, 3, 4, 5, 6};
  const uint8_t ip6[16] = {0xfe, 0x80, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 1};
  const std::string c16 = "AAECAwQFBgcICQoLDA0ODw";  // bytes 0x00..0x0f, 16 bytes
  const std::string c4 = "AAECAw";                    // bytes 00 01 02 03, 4 bytes
  const std::string c17 = "AAECAwQFBgcICQoLDA0ODxA";  // 17 bytes
  std::string resp = "stale";

  assert(!ap::signAppleChallenge(c16, ip4, 5, mac, resp));       // ipLen not 4 or 16
  assert(resp.empty());                                          // output cleared on failure
  assert(!ap::signAppleChallenge(c16, ip4, 0, mac, resp));
  assert(!ap::signAppleChallenge(c16, nullptr, 4, mac, resp));
  assert(!ap::signAppleChallenge(c16, ip4, 4, nullptr, resp));
  assert(!ap::signAppleChallenge("", ip4, 4, mac, resp));        // empty challenge
  assert(!ap::signAppleChallenge(c17, ip4, 4, mac, resp));       // challenge over 16 bytes
  assert(!ap::signAppleChallenge("@@@@", ip4, 4, mac, resp));    // not base64
  // IPv6 with a 16-byte challenge is 38 bytes: it does not fit the 32-byte payload.
  assert(!ap::signAppleChallenge(c16, ip6, 16, mac, resp));
  // IPv6 with a short challenge fits (4 + 16 + 6 = 26 bytes).
  assert(ap::signAppleChallenge(c4, ip6, 16, mac, resp));
  assert(!resp.empty());
  // A key that is not RSA, or garbage, is refused.
  assert(!ap::signAppleChallenge(c16, ip4, 4, mac, resp, "not a key"));
  assert(!ap::signAppleChallenge(c16, ip4, 4, mac, resp, nullptr));
  std::printf("apple-challenge input validation: ok\n");
}

void testRsaOaepRoundTrip(TestRng& rng) {
  TestKey key;
  assert(loadTestKey(key, rng));
  mbedtls_rsa_context* rsa = mbedtls_pk_rsa(key.pk);
  assert(rsa != nullptr);
  assert(mbedtls_rsa_set_padding(rsa, MBEDTLS_RSA_PKCS_V21, MBEDTLS_MD_SHA1) == 0);

  const std::array<unsigned char, 16> aesKey = {0x5a, 0x11, 0x3c, 0xe0, 0x07, 0x9b, 0x42, 0xfe,
                                                0x10, 0x88, 0xc3, 0x6d, 0x21, 0x9a, 0x5e, 0x04};
  std::array<unsigned char, 256> ct{};
  assert(mbedtls_rsa_rsaes_oaep_encrypt(rsa, mbedtls_ctr_drbg_random, &rng.drbg, nullptr, 0, 16,
                                        aesKey.data(), ct.data()) == 0);

  // 256 bytes: 342 characters unpadded, 344 with the "==" padding.
  const std::string unpadded = ap::base64Encode(ct.data(), ct.size());
  const std::string padded = ap::base64Encode(ct.data(), ct.size(), true);
  assert(unpadded.size() == 342 && unpadded.back() != '=');
  assert(padded.size() == 344 && padded.substr(342) == "==");

  uint8_t out[16] = {};
  assert(ap::decryptRsaAesKey(unpadded, out, ap::kRaopPrivateKeyPem));
  assert(std::memcmp(out, aesKey.data(), 16) == 0);
  std::memset(out, 0, sizeof out);
  assert(ap::decryptRsaAesKey(padded, out));  // default key, padded text
  assert(std::memcmp(out, aesKey.data(), 16) == 0);

  // A flipped ciphertext bit fails the OAEP check.
  std::array<unsigned char, 256> bad = ct;
  bad[100] ^= 0x01;
  assert(!ap::decryptRsaAesKey(ap::base64Encode(bad.data(), bad.size()), out));
  // A short ciphertext (not the modulus length) is refused before OAEP.
  assert(!ap::decryptRsaAesKey(ap::base64Encode(ct.data(), 255), out));
  // Garbage text and a null output are refused.
  assert(!ap::decryptRsaAesKey("!!!!", out));
  assert(!ap::decryptRsaAesKey(unpadded, nullptr));
  // A PEM that is not a key is refused.
  assert(!ap::decryptRsaAesKey(unpadded, out, "-----BEGIN NOTHING-----"));
  std::printf("rsa-oaep sha-1 round trip: ok\n");
}

void testAesIv() {
  uint8_t iv[16] = {};
  assert(ap::parseAesIv(ap::base64Encode(std::vector<uint8_t>(16, 0x2a).data(), 16), iv));
  for (uint8_t b : iv) assert(b == 0x2a);
  // The unpadded form of 16 bytes is 22 characters; the padded form is also valid.
  assert(ap::parseAesIv("KioqKioqKioqKioqKioqKg==", iv));
  assert(!ap::parseAesIv("KioqKioqKioqKioqKioq", iv));  // 15 bytes
  assert(!ap::parseAesIv("KioqKioqKioqKioqKioqKioq", iv));  // 18 bytes
  assert(!ap::parseAesIv("%%%%", iv));
  std::printf("aesiv parse: ok\n");
}

void testAesCbcDecrypt() {
  // NIST SP 800-38A F.2.1 (CBC-AES128.Encrypt), four blocks.
  const std::vector<uint8_t> key = fromHex("2b7e151628aed2a6abf7158809cf4f3c");
  const std::vector<uint8_t> iv = fromHex("000102030405060708090a0b0c0d0e0f");
  const std::vector<uint8_t> ct = fromHex(
      "7649abac8119b246cee98e9b12e9197d"
      "5086cb9b507219ee95db113a917678b2"
      "73bed6b8e3c1743b7116e69e22229516"
      "3ff1caa1681fac09120eca307586e1a7");
  const std::vector<uint8_t> pt = fromHex(
      "6bc1bee22e409f96e93d7e117393172a"
      "ae2d8a571e03ac9c9eb76fac45af8e51"
      "30c81c46a35ce411e5fbc1191a0a52ef"
      "f69f2445df4f9b17ad2b417be66c3710");
  assert(ct.size() == 64 && pt.size() == 64);

  // Four full blocks.
  std::vector<uint8_t> out(64, 0xee);
  assert(ap::decryptAudioPacket(key.data(), iv.data(), ct.data(), 64, out.data()));
  assert(out == pt);
  // The IV is used as a copy: decrypting again gives the same result.
  std::vector<uint8_t> again(64, 0);
  assert(ap::decryptAudioPacket(key.data(), iv.data(), ct.data(), 64, again.data()));
  assert(again == pt);

  // Full blocks plus a 5-byte tail: the tail is copied through unchanged.
  std::vector<uint8_t> in69 = ct;
  const std::vector<uint8_t> tail = {0x01, 0x23, 0x45, 0x67, 0x89};
  in69.insert(in69.end(), tail.begin(), tail.end());
  std::vector<uint8_t> out69(69, 0);
  assert(ap::decryptAudioPacket(key.data(), iv.data(), in69.data(), 69, out69.data()));
  assert(std::vector<uint8_t>(out69.begin(), out69.begin() + 64) == pt);
  assert(std::vector<uint8_t>(out69.begin() + 64, out69.end()) == tail);

  // A packet shorter than one block is all tail.
  const std::vector<uint8_t> shortPkt = {9, 8, 7};
  std::vector<uint8_t> outShort(3, 0);
  assert(ap::decryptAudioPacket(key.data(), iv.data(), shortPkt.data(), 3, outShort.data()));
  assert(outShort == shortPkt);

  // Empty packet: nothing to do, still a success.
  assert(ap::decryptAudioPacket(key.data(), iv.data(), nullptr, 0, nullptr));

  // In place: the same buffer for input and output, with and without a tail.
  std::vector<uint8_t> inPlace = ct;
  assert(ap::decryptAudioPacket(key.data(), iv.data(), inPlace.data(), 64, inPlace.data()));
  assert(inPlace == pt);
  std::vector<uint8_t> inPlaceTail = in69;
  assert(ap::decryptAudioPacket(key.data(), iv.data(), inPlaceTail.data(), 69, inPlaceTail.data()));
  assert(std::vector<uint8_t>(inPlaceTail.begin(), inPlaceTail.begin() + 64) == pt);
  assert(std::vector<uint8_t>(inPlaceTail.begin() + 64, inPlaceTail.end()) == tail);

  // Bad arguments are refused.
  assert(!ap::decryptAudioPacket(nullptr, iv.data(), ct.data(), 64, out.data()));
  assert(!ap::decryptAudioPacket(key.data(), iv.data(), ct.data(), 64, nullptr));
  std::printf("aes-128-cbc packet decrypt (full, tail, in place): ok\n");
}

}  // namespace

int main() {
  try {
    TestRng rng;
    testBase64Encode();
    testBase64DecodePaddedAndUnpadded();
    testBase64DecodeRejectsInvalid();
    testBase64RoundTrip();
    testAppleChallengeSignature(rng);
    testAppleChallengeCases();
    testRsaOaepRoundTrip(rng);
    testAesIv();
    testAesCbcDecrypt();
  } catch (const std::exception& e) {
    std::fprintf(stderr, "airplay_crypto_test: exception: %s\n", e.what());
    return 1;
  }
  std::printf("airplay_crypto_test: all passed\n");
  return 0;
}
