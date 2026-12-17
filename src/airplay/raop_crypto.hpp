// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
// AirPlay 1 (RAOP) crypto primitives: base64 (Apple's unpadded variant
// included), Apple-Challenge signing, RSA-OAEP(SHA-1) session key unwrap,
// the AES-IV parser, and AES-128-CBC audio packet decryption. Pure bytes in,
// bytes out; the caller owns the sockets and the session state.
#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

#include "airplay/raop_key.hpp"

namespace sr::airplay {

// Decodes standard base64. ASCII whitespace is ignored anywhere. Padding is
// optional: "Zg" and "Zg==" both decode to "f". If padding is present, the
// padded text must be complete (a multiple of 4 characters). Returns false
// on any other malformed input (bad alphabet, '=' in the middle, a length
// that is 1 mod 4, more than two '='). The empty string decodes to an empty
// vector and returns true.
bool base64Decode(std::string_view in, std::vector<uint8_t>& out);

// Standard base64 of the buffer. Padding is omitted unless withPadding is
// set. An empty input (or a null data pointer) gives an empty string.
std::string base64Encode(const uint8_t* data, size_t len, bool withPadding = false);

// Apple-Challenge response (RAOP): builds challenge || ip || mac, zero-padded
// to 32 bytes, and signs it with PKCS#1 v1.5 type-1 padding (raw data, no
// DigestInfo: what OpenSSL's RSA_private_encrypt with RSA_PKCS1_PADDING
// produces). The challenge is base64 (1 to 16 bytes once decoded), ipLen is
// 4 (IPv4) or 16 (IPv6), and mac is 6 bytes. Rejects a payload longer than 32
// bytes, which is a 16-byte IPv6 address with a 16-byte challenge.
// outResponseB64 gets the unpadded base64 of the signature.
bool signAppleChallenge(std::string_view challengeB64, const uint8_t* ipBytes, size_t ipLen,
                        const uint8_t mac[6], std::string& outResponseB64,
                        const char* privateKeyPem = kRaopPrivateKeyPem);

// Unwraps the rsaaeskey: base64 of an RSA-2048 ciphertext, decrypted with
// RSA-OAEP (SHA-1 for both the hash and MGF1). The plaintext must be exactly
// 16 bytes; it is written to outKey.
bool decryptRsaAesKey(std::string_view rsaaeskeyB64, uint8_t outKey[16],
                      const char* privateKeyPem = kRaopPrivateKeyPem);

// Parses the aesiv header: base64 of exactly 16 bytes.
bool parseAesIv(std::string_view aesivB64, uint8_t outIv[16]);

// AES-128-CBC decryption of one RTP audio payload. The first (len / 16) * 16
// bytes are decrypted with a fresh copy of iv (the IV resets per packet); the
// trailing len % 16 bytes are copied unchanged. in and out may be the same
// buffer (in place). Returns false only if the key cannot be set up.
// The per-packet IV reset is what the RAOP spec prescribes: every packet is
// decrypted independently, so a lost packet never corrupts the ones after it
// (loss recovery is order-independent). The price is that two packets whose
// plaintext shares a 16-byte-aligned prefix leak that the prefixes are equal;
// nothing worse, as each packet still chains from the same IV.
bool decryptAudioPacket(const uint8_t key[16], const uint8_t iv[16], const uint8_t* in,
                        size_t len, uint8_t* out);

}  // namespace sr::airplay
