// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 ZackBeal
// airplay session: the RAOP RTSP state machine driven end to end (OPTIONS,
// ANNOUNCE encrypted and not, SETUP, RECORD, SET_PARAMETER, FLUSH, TEARDOWN)
// plus its error paths.
#undef NDEBUG
#include <mbedtls/ctr_drbg.h>
#include <mbedtls/entropy.h>
#include <mbedtls/pk.h>
#include <mbedtls/rsa.h>

#include <cassert>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <initializer_list>
#include <string>
#include <utility>
#include <vector>

#include "airplay/raop_crypto.hpp"
#include "airplay/raop_session.hpp"
#include "airplay/rtsp.hpp"

namespace ap = sr::airplay;
namespace rtsp = sr::airplay::rtsp;

namespace {

using Headers = std::vector<std::pair<std::string, std::string>>;

// Apple's sample challenge: 16 bytes, unpadded base64.
constexpr const char kChallenge[] = "AAECAwQFBgcICQoLDA0ODw";

// Deterministic-enough RNG for the test's own RSA encryption.
struct TestRng {
  mbedtls_entropy_context entropy;
  mbedtls_ctr_drbg_context drbg;
  TestRng() {
    mbedtls_entropy_init(&entropy);
    mbedtls_ctr_drbg_init(&drbg);
    static const unsigned char pers[] = "airplay_session_test";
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

// RSA-OAEP(SHA-1) encryption of a 16-byte AES key to the published key, as an
// unpadded base64 rsaaeskey value (what a sender puts in the SDP).
std::string encryptAesKeyB64(const uint8_t key[16], TestRng& rng) {
  TestKey k;
  assert(loadTestKey(k, rng));
  mbedtls_rsa_context* rsa = mbedtls_pk_rsa(k.pk);
  assert(rsa != nullptr);
  assert(mbedtls_rsa_set_padding(rsa, MBEDTLS_RSA_PKCS_V21, MBEDTLS_MD_SHA1) == 0);
  unsigned char ct[256] = {};
  assert(mbedtls_rsa_rsaes_oaep_encrypt(rsa, mbedtls_ctr_drbg_random, &rng.drbg, nullptr, 0, 16, key,
                                        ct) == 0);
  return ap::base64Encode(ct, sizeof ct);
}

ap::SessionConfig makeConfig() {
  ap::SessionConfig cfg;
  cfg.localIpv4 = {192, 168, 1, 50};
  cfg.mac = {0x00, 0x11, 0x22, 0x33, 0x44, 0x55};
  cfg.serverPort = 5000;
  cfg.controlPort = 5001;
  cfg.timingPort = 5002;
  return cfg;
}

// Records every callback so the tests can check what fired and with what.
struct Recorder {
  int announces = 0;
  bool announceEncrypted = false;
  uint8_t announceKey[16] = {};
  uint8_t announceIv[16] = {};
  std::string codec;
  uint32_t sampleRate = 0;
  uint8_t channels = 0;

  int setups = 0;
  uint16_t control = 0;
  uint16_t timing = 0;

  int records = 0;
  bool recordHasSeq = false;
  uint16_t recordSeq = 0;
  uint32_t recordRtptime = 0;

  int flushes = 0;
  bool flushHasSeq = false;
  uint16_t flushSeq = 0;
  uint32_t flushRtptime = 0;

  int metas = 0;
  ap::TrackMeta meta;

  int covers = 0;
  std::string coverMime;
  bool coverNull = false;
  std::vector<uint8_t> coverData;

  int volumes = 0;
  float volume = 0.0f;

  int teardowns = 0;

  int dacps = 0;
  std::string dacpId;
  std::string activeRemote;
};

ap::SessionCallbacks wire(Recorder& r) {
  ap::SessionCallbacks cb;
  cb.onAnnounce = [&r](const ap::SdpInfo& info, const uint8_t key[16], const uint8_t iv[16],
                       bool encrypted) {
    ++r.announces;
    r.announceEncrypted = encrypted;
    std::memcpy(r.announceKey, key, 16);
    std::memcpy(r.announceIv, iv, 16);
    r.codec = info.codec;
    r.sampleRate = info.sampleRate;
    r.channels = info.channels;
  };
  cb.onSetup = [&r](uint16_t control, uint16_t timing) {
    ++r.setups;
    r.control = control;
    r.timing = timing;
  };
  cb.onRecord = [&r](bool hasSeq, uint16_t seq, uint32_t rtptime) {
    ++r.records;
    r.recordHasSeq = hasSeq;
    r.recordSeq = seq;
    r.recordRtptime = rtptime;
  };
  cb.onFlush = [&r](bool hasSeq, uint16_t seq, uint32_t rtptime) {
    ++r.flushes;
    r.flushHasSeq = hasSeq;
    r.flushSeq = seq;
    r.flushRtptime = rtptime;
  };
  cb.onMetadata = [&r](const ap::TrackMeta& m) {
    ++r.metas;
    r.meta = m;
  };
  cb.onCover = [&r](std::string_view mime, const uint8_t* data, size_t len) {
    ++r.covers;
    r.coverMime.assign(mime.data(), mime.size());
    r.coverNull = data == nullptr;
    r.coverData.clear();
    if (data != nullptr) r.coverData.assign(data, data + len);
  };
  cb.onVolume = [&r](float db) {
    ++r.volumes;
    r.volume = db;
  };
  cb.onTeardown = [&r]() { ++r.teardowns; };
  cb.onDacp = [&r](const std::string& dacpId, const std::string& activeRemote) {
    ++r.dacps;
    r.dacpId = dacpId;
    r.activeRemote = activeRemote;
  };
  return cb;
}

// A raw RTSP request. An empty cseq omits the CSeq header.
std::string makeRequest(const std::string& method, const std::string& cseq, const Headers& headers = {},
                        const std::string& body = "") {
  std::string s = method + " rtsp://192.168.1.50/1234 RTSP/1.0\r\n";
  if (!cseq.empty()) s += "CSeq: " + cseq + "\r\n";
  for (const auto& h : headers) s += h.first + ": " + h.second + "\r\n";
  if (!body.empty()) s += "Content-Length: " + std::to_string(body.size()) + "\r\n";
  s += "\r\n";
  s += body;
  return s;
}

// Parses the raw request the way the caller would, then dispatches it.
std::string sendRaw(ap::RaopSession& session, const std::string& raw) {
  const auto parsed = rtsp::parseRequest(raw);
  assert(parsed.has_value());
  return session.handleRequest(parsed->req);
}

int statusOf(const std::string& resp) {
  assert(resp.compare(0, 9, "RTSP/1.0 ") == 0);
  return std::stoi(resp.substr(9, 3));
}

bool hasLine(const std::string& resp, const std::string& line) {
  return resp.find("\r\n" + line + "\r\n") != std::string::npos;
}

std::string headerValue(const std::string& resp, const std::string& name) {
  const std::string key = "\r\n" + name + ": ";
  const size_t p = resp.find(key);
  if (p == std::string::npos) return {};
  const size_t start = p + key.size();
  return resp.substr(start, resp.find("\r\n", start) - start);
}

void appendBe32(std::string& out, uint32_t v) {
  for (int shift = 24; shift >= 0; shift -= 8) out.push_back(static_cast<char>((v >> shift) & 0xff));
}

void appendTlv(std::string& out, const char (&tag)[5], const std::string& payload) {
  out.append(tag, 4);
  appendBe32(out, static_cast<uint32_t>(payload.size()));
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

// A minimal AppleLossless SDP. Keys are added only when both are given.
std::string sdpBody(const std::string& rsaB64, const std::string& ivB64) {
  std::string s =
      "v=0\r\n"
      "o=iTunes 3412345678 0 IN IP4 192.168.1.2\r\n"
      "s=iTunes\r\n"
      "c=IN IP4 192.168.1.2\r\n"
      "t=0 0\r\n"
      "m=audio 0 RTP/AVP 96\r\n"
      "a=rtpmap:96 AppleLossless\r\n"
      "a=fmtp:96 352 0 16 40 10 14 2 255 0 0 44100\r\n";
  if (!rsaB64.empty()) s += "a=rsaaeskey:" + rsaB64 + "\r\n";
  if (!ivB64.empty()) s += "a=aesiv:" + ivB64 + "\r\n";
  s += "a=min-latency:11025\r\n";
  return s;
}

const uint8_t kAesKey[16] = {0x5a, 0x11, 0x3c, 0xe0, 0x07, 0x9b, 0x42, 0xfe,
                             0x10, 0x88, 0xc3, 0x6d, 0x21, 0x9a, 0x5e, 0x04};
const uint8_t kAesIv[16] = {0x2a, 0x2a, 0x2a, 0x2a, 0x2a, 0x2a, 0x2a, 0x2a,
                            0x2a, 0x2a, 0x2a, 0x2a, 0x2a, 0x2a, 0x2a, 0x2a};

void testOptionsAppleChallenge() {
  const ap::SessionConfig cfg = makeConfig();
  Recorder rec;
  ap::RaopSession s(cfg, wire(rec));

  const std::string resp = sendRaw(s, makeRequest("OPTIONS", "1", {{"Apple-Challenge", kChallenge}}));
  assert(statusOf(resp) == 200);
  assert(hasLine(resp, "CSeq: 1"));
  assert(hasLine(resp, "Server: AirTunes/105.1"));
  assert(resp.find("Radio305") == std::string::npos);
  assert(hasLine(resp, "Public: ANNOUNCE, SETUP, RECORD, PAUSE, FLUSH, TEARDOWN, OPTIONS, "
                       "GET_PARAMETER, SET_PARAMETER"));

  // Apple-Response is the RSA signature of challenge || ip || mac, and the
  // signing is deterministic, so it must equal a direct call.
  std::string expected;
  assert(ap::signAppleChallenge(kChallenge, cfg.localIpv4.data(), 4, cfg.mac.data(), expected));
  assert(!expected.empty());
  assert(headerValue(resp, "Apple-Response") == expected);
  assert(s.state() == ap::SessionState::Init);
  assert(!s.closed());
  std::printf("options with apple-challenge: ok\n");
}

void testEncryptedLifecycle(TestRng& rng) {
  const std::string rsaB64 = encryptAesKeyB64(kAesKey, rng);
  const std::string ivB64 = ap::base64Encode(kAesIv, 16);
  Recorder rec;
  ap::RaopSession s(makeConfig(), wire(rec));

  // OPTIONS first, as every sender does.
  std::string resp = sendRaw(s, makeRequest("OPTIONS", "1", {{"Apple-Challenge", kChallenge}}));
  assert(statusOf(resp) == 200);

  // ANNOUNCE with an RSA-wrapped key and IV: both are unwrapped for the caller.
  resp = sendRaw(s, makeRequest("ANNOUNCE", "2", {{"Content-Type", "application/sdp"}},
                                sdpBody(rsaB64, ivB64)));
  assert(statusOf(resp) == 200);
  assert(hasLine(resp, "CSeq: 2"));
  assert(s.state() == ap::SessionState::Announced);
  assert(rec.announces == 1);
  assert(rec.announceEncrypted);
  assert(std::memcmp(rec.announceKey, kAesKey, 16) == 0);
  assert(std::memcmp(rec.announceIv, kAesIv, 16) == 0);
  assert(rec.codec == "AppleLossless");
  assert(s.sdp().encrypted);
  assert(s.sdp().sessionName == "iTunes");
  assert(s.sdp().alac.valid);

  // SETUP: the client's ports come in, ours go back.
  resp = sendRaw(s, makeRequest("SETUP", "3",
                                {{"Transport", "RTP/AVP/UDP;unicast;mode=record;control_port=6001;timing_port=6002"}}));
  assert(statusOf(resp) == 200);
  assert(s.state() == ap::SessionState::Setup);
  assert(rec.setups == 1);
  assert(rec.control == 6001);
  assert(rec.timing == 6002);
  assert(headerValue(resp, "Transport") ==
         "RTP/AVP/UDP;unicast;mode=record;server_port=5000;control_port=5001;timing_port=5002");
  assert(hasLine(resp, "Session: 1"));
  assert(hasLine(resp, "Audio-Jack-Status: connected; type=analog"));

  // RECORD with RTP-Info: the start sequence and rtptime, and our latency back.
  resp = sendRaw(s, makeRequest("RECORD", "4", {{"RTP-Info", "seq=100;rtptime=4410"}}));
  assert(statusOf(resp) == 200);
  assert(hasLine(resp, "Audio-Latency: 11025"));
  assert(s.state() == ap::SessionState::Recording);
  assert(rec.records == 1);
  assert(rec.recordHasSeq);
  assert(rec.recordSeq == 100);
  assert(rec.recordRtptime == 4410);

  // SET_PARAMETER: volume (text/parameters).
  resp = sendRaw(s, makeRequest("SET_PARAMETER", "5", {{"Content-Type", "text/parameters"}},
                                "volume: -14.5\r\n"));
  assert(statusOf(resp) == 200);
  assert(rec.volumes == 1);
  assert(std::fabs(rec.volume + 14.5f) < 1e-4f);

  // SET_PARAMETER: DMAP track metadata.
  resp = sendRaw(s, makeRequest("SET_PARAMETER", "6", {{"Content-Type", "application/x-dmap-tagged"}},
                                dmapBody("Song", "Artist", "Album")));
  assert(statusOf(resp) == 200);
  assert(rec.metas == 1);
  assert(rec.meta.title == "Song");
  assert(rec.meta.artist == "Artist");
  assert(rec.meta.album == "Album");

  // SET_PARAMETER: JPEG cover, passed through byte for byte.
  const std::string jpeg = std::string("\xff\xd8\xff\xe0", 4) + "\x00\x10JFIF";
  resp = sendRaw(s, makeRequest("SET_PARAMETER", "7", {{"Content-Type", "image/jpeg"}}, jpeg));
  assert(statusOf(resp) == 200);
  assert(rec.covers == 1);
  assert(rec.coverMime == "image/jpeg");
  assert(!rec.coverNull);
  assert(rec.coverData.size() == jpeg.size());
  assert(std::memcmp(rec.coverData.data(), jpeg.data(), jpeg.size()) == 0);

  // image/none: the cover is cleared (null, zero length).
  resp = sendRaw(s, makeRequest("SET_PARAMETER", "8", {{"Content-Type", "image/none"}}));
  assert(statusOf(resp) == 200);
  assert(rec.covers == 2);
  assert(rec.coverMime == "image/none");
  assert(rec.coverNull);
  assert(rec.coverData.empty());

  // An empty image/png body also clears the cover.
  resp = sendRaw(s, makeRequest("SET_PARAMETER", "9", {{"Content-Type", "image/png"}}));
  assert(statusOf(resp) == 200);
  assert(rec.covers == 3);
  assert(rec.coverMime == "image/png");
  assert(rec.coverNull);

  // FLUSH: keeps the session recording, reports the next sequence.
  resp = sendRaw(s, makeRequest("FLUSH", "10", {{"RTP-Info", "seq=200;rtptime=8820"}}));
  assert(statusOf(resp) == 200);
  assert(s.state() == ap::SessionState::Recording);
  assert(rec.flushes == 1);
  assert(rec.flushHasSeq);
  assert(rec.flushSeq == 200);
  assert(rec.flushRtptime == 8820);

  // PAUSE and GET_PARAMETER are acknowledged with no callback.
  resp = sendRaw(s, makeRequest("PAUSE", "11"));
  assert(statusOf(resp) == 200);
  resp = sendRaw(s, makeRequest("GET_PARAMETER", "12"));
  assert(statusOf(resp) == 200);
  assert(hasLine(resp, "Content-Length: 0"));
  assert(s.state() == ap::SessionState::Recording);

  // GET_PARAMETER asking for volume gets the fixed volume back.
  resp = sendRaw(s, makeRequest("GET_PARAMETER", "12",
                                {{"Content-Type", "text/parameters"}}, "volume\r\n"));
  assert(statusOf(resp) == 200);
  assert(hasLine(resp, "Content-Type: text/parameters"));
  assert(hasLine(resp, "Content-Length: 18"));
  assert(resp.size() >= 18 && resp.compare(resp.size() - 18, 18, "volume: 0.000000\r\n") == 0);

  // TEARDOWN: Connection: close, the session is closed, the callback fires once.
  resp = sendRaw(s, makeRequest("TEARDOWN", "13"));
  assert(statusOf(resp) == 200);
  assert(hasLine(resp, "Connection: close"));
  assert(rec.teardowns == 1);
  assert(s.closed());
  assert(s.state() == ap::SessionState::Closed);

  // After teardown everything is refused, including OPTIONS, and
  // nothing fires.
  resp = sendRaw(s, makeRequest("RECORD", "14"));
  assert(statusOf(resp) == 455);
  resp = sendRaw(s, makeRequest("TEARDOWN", "15"));
  assert(statusOf(resp) == 455);
  assert(rec.teardowns == 1);
  assert(rec.records == 1);
  resp = sendRaw(s, makeRequest("OPTIONS", "16"));
  assert(statusOf(resp) == 455);
  assert(hasLine(resp, "CSeq: 16"));
  assert(s.closed());
  resp = sendRaw(s, makeRequest("GET_PARAMETER", "17", {{"Content-Type", "text/parameters"}},
                                "volume\r\n"));
  assert(statusOf(resp) == 455);
  assert(s.closed());
  std::printf("encrypted lifecycle (options, announce, setup, record, params, flush, teardown): ok\n");
}

void testUnencryptedAnnounce() {
  Recorder rec;
  ap::RaopSession s(makeConfig(), wire(rec));

  // Unencrypted AppleLossless: key and iv are zero-filled, encrypted is false.
  std::string resp = sendRaw(s, makeRequest("ANNOUNCE", "1", {{"Content-Type", "application/sdp"}},
                                            sdpBody("", "")));
  assert(statusOf(resp) == 200);
  assert(s.state() == ap::SessionState::Announced);
  assert(rec.announces == 1);
  assert(!rec.announceEncrypted);
  for (uint8_t b : rec.announceKey) assert(b == 0);
  for (uint8_t b : rec.announceIv) assert(b == 0);
  assert(!s.sdp().encrypted);
  assert(s.sdp().rsaaeskeyB64.empty());

  // A second ANNOUNCE is allowed while announced; it replaces the stored SDP.
  resp = sendRaw(s, makeRequest("ANNOUNCE", "2", {}, "v=0\r\ns=Radio305\r\nm=audio 0 RTP/AVP 97\r\n"
                                                     "a=rtpmap:97 L16/48000/1\r\n"));
  assert(statusOf(resp) == 200);
  assert(rec.announces == 2);
  assert(rec.codec == "L16");
  assert(rec.sampleRate == 48000);
  assert(rec.channels == 1);
  assert(s.sdp().sessionName == "Radio305");
  assert(!s.sdp().alac.valid);

  // RECORD with no RTP-Info still records, with hasSeq false.
  resp = sendRaw(s, makeRequest("SETUP", "3", {{"Transport", "RTP/AVP/UDP;unicast;mode=record;"
                                                              "control_port=6001;timing_port=6002"}}));
  assert(statusOf(resp) == 200);
  resp = sendRaw(s, makeRequest("RECORD", "4"));
  assert(statusOf(resp) == 200);
  assert(rec.records == 1);
  assert(!rec.recordHasSeq);
  assert(rec.recordSeq == 0);
  assert(rec.recordRtptime == 0);

  // Malformed RTP-Info fields are ignored, not fatal.
  resp = sendRaw(s, makeRequest("FLUSH", "5", {{"RTP-Info", "seq=abc;rtptime=x"}}));
  assert(statusOf(resp) == 200);
  assert(rec.flushes == 1);
  assert(!rec.flushHasSeq);
  assert(rec.flushRtptime == 0);
  std::printf("unencrypted announce and record without rtp-info: ok\n");
}

void testDacpHeaders() {
  auto dacp = [](const char* id, const char* remote) {
    return Headers{{"DACP-ID", id}, {"Active-Remote", remote}};
  };

  // Both headers on ANNOUNCE: reported once, trimmed.
  {
    Recorder rec;
    ap::RaopSession s(makeConfig(), wire(rec));
    std::string resp = sendRaw(s, makeRequest("ANNOUNCE", "1",
                                              {{"DACP-ID", " 0A1b2C "},
                                               {"Active-Remote", "\t987654321 "},
                                               {"Content-Type", "application/sdp"}},
                                              sdpBody("", "")));
    assert(statusOf(resp) == 200);
    assert(rec.dacps == 1);
    assert(rec.dacpId == "0A1b2C");
    assert(rec.activeRemote == "987654321");

    // Unchanged headers on a later request do not re-fire.
    resp = sendRaw(s, makeRequest("SETUP", "2",
                                  {{"Transport", "control_port=6001;timing_port=6002"},
                                   {"DACP-ID", "0A1b2C"},
                                   {"Active-Remote", "987654321"}}));
    assert(statusOf(resp) == 200);
    assert(rec.dacps == 1);
    // A request carrying neither header also does not re-fire.
    resp = sendRaw(s, makeRequest("RECORD", "3"));
    assert(statusOf(resp) == 200);
    assert(rec.dacps == 1);

    // Updated Active-Remote on RECORD fires with the retained DACP-ID.
    resp = sendRaw(s, makeRequest("RECORD", "4", dacp("0A1b2C", "111222333")));
    assert(statusOf(resp) == 200);
    assert(rec.dacps == 2);
    assert(rec.dacpId == "0A1b2C");
    assert(rec.activeRemote == "111222333");

    // TEARDOWN clears the pair; afterwards the closed session ignores
    // even valid new headers.
    resp = sendRaw(s, makeRequest("TEARDOWN", "5"));
    assert(statusOf(resp) == 200);
    assert(rec.teardowns == 1);
    assert(s.closed());
    resp = sendRaw(s, makeRequest("OPTIONS", "6", dacp("FF00", "42")));
    assert(statusOf(resp) == 455);
    assert(rec.dacps == 2);
  }

  // Split across requests: DACP-ID on OPTIONS, Active-Remote on SETUP.
  {
    Recorder rec;
    ap::RaopSession s(makeConfig(), wire(rec));
    std::string resp = sendRaw(s, makeRequest("OPTIONS", "1", {{"DACP-ID", "DEADBEEF"}}));
    assert(statusOf(resp) == 200);
    assert(rec.dacps == 0);
    resp = sendRaw(s, makeRequest("ANNOUNCE", "2", {{"Content-Type", "application/sdp"}},
                                  sdpBody("", "")));
    assert(statusOf(resp) == 200);
    assert(rec.dacps == 0);
    resp = sendRaw(s, makeRequest("SETUP", "3",
                                  {{"Transport", "control_port=6001;timing_port=6002"},
                                   {"Active-Remote", "424242"}}));
    assert(statusOf(resp) == 200);
    assert(rec.dacps == 1);
    assert(rec.dacpId == "DEADBEEF");
    assert(rec.activeRemote == "424242");

    // Updated DACP-ID only, on OPTIONS, fires with the retained remote.
    resp = sendRaw(s, makeRequest("OPTIONS", "4", {{"DACP-ID", "00c0ffee"}}));
    assert(statusOf(resp) == 200);
    assert(rec.dacps == 2);
    assert(rec.dacpId == "00c0ffee");
    assert(rec.activeRemote == "424242");
  }

  // Invalid and injected values are rejected per field: the last valid
  // value is retained and reported with any new valid partner value.
  {
    Recorder rec;
    ap::RaopSession s(makeConfig(), wire(rec));
    assert(statusOf(sendRaw(s, makeRequest("OPTIONS", "1", dacp("ABC123", "12345")))) == 200);
    assert(rec.dacps == 1);

    // Non-hex DACP-ID and non-decimal Active-Remote: nothing changes.
    assert(statusOf(sendRaw(s, makeRequest("OPTIONS", "2", dacp("XYZ!", "12a")))) == 200);
    assert(rec.dacps == 1);
    // Over-long values (33 hex chars, 17 digits) are rejected.
    assert(statusOf(sendRaw(s, makeRequest("OPTIONS", "3",
                                           dacp("0123456789ABCDEF0123456789ABCDEF0",
                                                "12345678901234567")))) == 200);
    assert(rec.dacps == 1);
    // Empty and whitespace-padded-to-empty values are rejected.
    assert(statusOf(sendRaw(s, makeRequest("OPTIONS", "4", dacp("", "  \t")))) == 200);
    assert(rec.dacps == 1);

    // One valid field updates alongside the retained partner.
    assert(statusOf(sendRaw(s, makeRequest("OPTIONS", "5", dacp("nothex", "777")))) == 200);
    assert(rec.dacps == 2);
    assert(rec.dacpId == "ABC123");
    assert(rec.activeRemote == "777");
    assert(statusOf(sendRaw(s, makeRequest("OPTIONS", "6", dacp("DEF456", "7x")))) == 200);
    assert(rec.dacps == 3);
    assert(rec.dacpId == "DEF456");
    assert(rec.activeRemote == "777");

    // Header injection attempts built directly (raw parsing cannot carry
    // CR/LF inside a value): rejected, never echoed in the response.
    rtsp::Request req;
    req.method = "OPTIONS";
    req.target = "*";
    req.version = "RTSP/1.0";
    req.headers = {{"CSeq", "7"},
                   {"DACP-ID", "ABC\r\nInjected: evil"},
                   {"Active-Remote", "999\r\nInjected: evil"}};
    const std::string resp = s.handleRequest(req);
    assert(statusOf(resp) == 200);
    assert(resp.find("Injected") == std::string::npos);
    assert(rec.dacps == 3);
    assert(rec.dacpId == "DEF456");
    assert(rec.activeRemote == "777");

    // Internal spaces and mixed separators are not hex/digits.
    req.headers = {{"CSeq", "8"}, {"DACP-ID", "AB CD"}, {"Active-Remote", "12 34"}};
    assert(statusOf(s.handleRequest(req)) == 200);
    assert(rec.dacps == 3);
  }

  // Boundary lengths: 32 hex chars and 16 digits are accepted, a single
  // char/digit too.
  {
    Recorder rec;
    ap::RaopSession s(makeConfig(), wire(rec));
    assert(statusOf(sendRaw(s, makeRequest("OPTIONS", "1",
                                           dacp("0123456789abcdef0123456789ABCDEF",
                                                "1234567890123456")))) == 200);
    assert(rec.dacps == 1);
    assert(rec.dacpId.size() == 32);
    assert(rec.activeRemote.size() == 16);
    assert(statusOf(sendRaw(s, makeRequest("OPTIONS", "2", dacp("f", "0")))) == 200);
    assert(rec.dacps == 2);
    assert(rec.dacpId == "f");
    assert(rec.activeRemote == "0");
  }

  // A bad CSeq means the headers are not even considered.
  {
    Recorder rec;
    ap::RaopSession s(makeConfig(), wire(rec));
    rtsp::Request req;
    req.method = "OPTIONS";
    req.target = "*";
    req.version = "RTSP/1.0";
    req.headers = {{"CSeq", "1;evil"}, {"DACP-ID", "ABC123"}, {"Active-Remote", "123"}};
    const std::string resp = s.handleRequest(req);
    assert(statusOf(resp) == 400);
    assert(rec.dacps == 0);
    // The valid pair then arrives cleanly on the next good request.
    assert(statusOf(sendRaw(s, makeRequest("OPTIONS", "1", dacp("ABC123", "123")))) == 200);
    assert(rec.dacps == 1);
  }
  std::printf("dacp headers (announce, split, record update, invalid, duplicate, teardown): ok\n");
}

// The DACP pair is latched only by an accepted (2xx/3xx) request on a live
// session: refused requests (4xx, or any request on a closed session) never
// replace the remote-control identity, not even by leaving a half pair behind.
void testDacpLatchOnlyOnAccepted() {
  auto dacp = [](const char* id, const char* remote) {
    return Headers{{"DACP-ID", id}, {"Active-Remote", remote}};
  };
  {
    Recorder rec;
    ap::RaopSession s(makeConfig(), wire(rec));
    // RECORD in Init is refused (455): the pair is not latched or reported.
    assert(statusOf(sendRaw(s, makeRequest("RECORD", "1", dacp("aaa", "111")))) == 455);
    assert(rec.dacps == 0);
    // An unknown method is refused (405): not latched either.
    assert(statusOf(sendRaw(s, makeRequest("FOO", "2", dacp("bbb", "222")))) == 405);
    assert(rec.dacps == 0);
    // An accepted request with only a DACP-ID stores it but reports nothing:
    // the refused pair left no Active-Remote behind.
    assert(statusOf(sendRaw(s, makeRequest("OPTIONS", "3", {{"DACP-ID", "ccc"}}))) == 200);
    assert(rec.dacps == 0);
    // An accepted request with both headers is reported.
    assert(statusOf(sendRaw(s, makeRequest("OPTIONS", "4", dacp("ccc", "333")))) == 200);
    assert(rec.dacps == 1);
    assert(rec.dacpId == "ccc");
    assert(rec.activeRemote == "333");
  }
  {
    // A closed session ignores a valid pair on a refused request.
    Recorder rec;
    ap::RaopSession s(makeConfig(), wire(rec));
    assert(statusOf(sendRaw(s, makeRequest("ANNOUNCE", "1", {}, sdpBody("", "")))) == 200);
    assert(statusOf(sendRaw(s, makeRequest("TEARDOWN", "2"))) == 200);
    assert(s.closed());
    assert(statusOf(sendRaw(s, makeRequest("RECORD", "3", dacp("ddd", "444")))) == 455);
    assert(rec.dacps == 0);
  }
  std::printf("dacp latch only on accepted requests: ok\n");
}

void testErrorPaths(TestRng& rng) {
  // An unknown method is 405 with CSeq echoed and no state change.
  {
    Recorder rec;
    ap::RaopSession s(makeConfig(), wire(rec));
    const std::string resp = sendRaw(s, makeRequest("FOO", "7"));
    assert(statusOf(resp) == 405);
    assert(hasLine(resp, "CSeq: 7"));
    assert(hasLine(resp, "Server: AirTunes/105.1"));
    assert(s.state() == ap::SessionState::Init);
  }

  // Methods that the state does not allow get 455 and fire nothing.
  {
    Recorder rec;
    ap::RaopSession s(makeConfig(), wire(rec));
    for (const char* m : {"SETUP", "RECORD", "FLUSH", "SET_PARAMETER", "GET_PARAMETER", "PAUSE", "TEARDOWN"}) {
      const std::string resp = sendRaw(s, makeRequest(m, "1"));
      assert(statusOf(resp) == 455);
    }
    assert(s.state() == ap::SessionState::Init);
    assert(rec.setups == 0 && rec.records == 0 && rec.flushes == 0 && rec.teardowns == 0);
  }

  // ANNOUNCE is refused once set up or recording.
  {
    Recorder rec;
    ap::RaopSession s(makeConfig(), wire(rec));
    assert(statusOf(sendRaw(s, makeRequest("ANNOUNCE", "1", {}, sdpBody("", "")))) == 200);
    assert(statusOf(sendRaw(s, makeRequest("SETUP", "2",
                                           {{"Transport", "RTP/AVP/UDP;unicast;control_port=6001;timing_port=6002"}}))) == 200);
    assert(statusOf(sendRaw(s, makeRequest("ANNOUNCE", "3", {}, sdpBody("", "")))) == 455);
    assert(s.state() == ap::SessionState::Setup);
    assert(rec.announces == 1);
    // SETUP is refused once already set up.
    assert(statusOf(sendRaw(s, makeRequest("SETUP", "4",
                                           {{"Transport", "RTP/AVP/UDP;unicast;control_port=6001;timing_port=6002"}}))) == 455);
    assert(rec.setups == 1);
  }

  // A request without CSeq gets a response without a CSeq line.
  {
    Recorder rec;
    ap::RaopSession s(makeConfig(), wire(rec));
    const std::string resp = sendRaw(s, makeRequest("OPTIONS", ""));
    assert(statusOf(resp) == 200);
    assert(resp.find("CSeq:") == std::string::npos);
  }

  // A CSeq that is not plain ASCII digits is 400 and is never echoed,
  // so it cannot inject headers into the response.
  {
    Recorder rec;
    ap::RaopSession s(makeConfig(), wire(rec));
    std::string resp = sendRaw(s, makeRequest("OPTIONS", "12a"));
    assert(statusOf(resp) == 400);
    assert(resp.find("CSeq:") == std::string::npos);
    resp = sendRaw(s, makeRequest("OPTIONS", "1;evil"));
    assert(statusOf(resp) == 400);
    assert(resp.find("evil") == std::string::npos);
    assert(s.state() == ap::SessionState::Init);

    rtsp::Request req;
    req.method = "OPTIONS";
    req.target = "*";
    req.version = "RTSP/1.0";
    req.headers = {{"CSeq", "1\r\nInjected: evil"}};
    resp = s.handleRequest(req);
    assert(statusOf(resp) == 400);
    assert(resp.find("Injected:") == std::string::npos);
    assert(resp.find("CSeq:") == std::string::npos);
    assert(s.state() == ap::SessionState::Init);
  }

  // GET_PARAMETER without a volume request stays an empty 200, and with
  // one returns the fixed volume line.
  {
    Recorder rec;
    ap::RaopSession s(makeConfig(), wire(rec));
    assert(statusOf(sendRaw(s, makeRequest("ANNOUNCE", "1", {}, sdpBody("", "")))) == 200);
    std::string resp = sendRaw(s, makeRequest("GET_PARAMETER", "2", {{"Content-Type", "text/parameters"}},
                                              "progress\r\n"));
    assert(statusOf(resp) == 200);
    assert(hasLine(resp, "Content-Length: 0"));
    resp = sendRaw(s, makeRequest("GET_PARAMETER", "3", {{"Content-Type", "text/parameters"}},
                                  "volume\r\n"));
    assert(statusOf(resp) == 200);
    assert(hasLine(resp, "Content-Type: text/parameters"));
    assert(hasLine(resp, "Content-Length: 18"));
    assert(resp.size() >= 18 && resp.compare(resp.size() - 18, 18, "volume: 0.000000\r\n") == 0);
  }

  // A malformed Apple-Challenge is 400, with no Apple-Response attached.
  {
    Recorder rec;
    ap::RaopSession s(makeConfig(), wire(rec));
    std::string resp = sendRaw(s, makeRequest("OPTIONS", "1", {{"Apple-Challenge", "@@@@"}}));
    assert(statusOf(resp) == 400);
    assert(resp.find("Apple-Response:") == std::string::npos);
    // A 17-byte challenge is also refused.
    resp = sendRaw(s, makeRequest("OPTIONS", "2", {{"Apple-Challenge", "AAECAwQFBgcICQoLDA0ODxA"}}));
    assert(statusOf(resp) == 400);
    assert(s.state() == ap::SessionState::Init);
  }

  // ANNOUNCE with a malformed SDP is 400 and leaves the session in Init.
  {
    Recorder rec;
    ap::RaopSession s(makeConfig(), wire(rec));
    const std::string resp = sendRaw(s, makeRequest("ANNOUNCE", "1", {}, "v=0\r\ns=x\r\n"));
    assert(statusOf(resp) == 400);
    assert(s.state() == ap::SessionState::Init);
    assert(rec.announces == 0);
    assert(s.sdp().codec.empty());
  }

  // Only one of rsaaeskey / aesiv is a parse error (parseSdp rejects it).
  {
    Recorder rec;
    ap::RaopSession s(makeConfig(), wire(rec));
    const std::string rsaB64 = encryptAesKeyB64(kAesKey, rng);
    const std::string resp = sendRaw(s, makeRequest("ANNOUNCE", "1", {}, sdpBody(rsaB64, "")));
    assert(statusOf(resp) == 400);
    assert(s.state() == ap::SessionState::Init);
    assert(rec.announces == 0);
  }

  // Encrypted ANNOUNCE with an rsaaeskey that does not decrypt, and with a bad aesiv: 400.
  {
    Recorder rec;
    ap::RaopSession s(makeConfig(), wire(rec));
    const std::string rsaB64 = encryptAesKeyB64(kAesKey, rng);
    const std::string ivB64 = ap::base64Encode(kAesIv, 16);
    assert(statusOf(sendRaw(s, makeRequest("ANNOUNCE", "1", {}, sdpBody("!!!!", ivB64)))) == 400);
    assert(statusOf(sendRaw(s, makeRequest("ANNOUNCE", "2", {}, sdpBody(rsaB64, "%%%%")))) == 400);
    assert(s.state() == ap::SessionState::Init);
    assert(rec.announces == 0);
  }

  // SETUP without usable ports is 400 and does not change the state.
  {
    Recorder rec;
    ap::RaopSession s(makeConfig(), wire(rec));
    assert(statusOf(sendRaw(s, makeRequest("ANNOUNCE", "1", {}, sdpBody("", "")))) == 200);
    assert(statusOf(sendRaw(s, makeRequest("SETUP", "2"))) == 400);
    assert(statusOf(sendRaw(s, makeRequest("SETUP", "3", {{"Transport", "RTP/AVP/UDP;unicast;mode=record"}}))) == 400);
    assert(statusOf(sendRaw(s, makeRequest("SETUP", "4", {{"Transport", "RTP/AVP/UDP;control_port=6001"}}))) == 400);
    assert(statusOf(sendRaw(s, makeRequest("SETUP", "5", {{"Transport", "control_port=0;timing_port=6002"}}))) == 400);
    assert(statusOf(sendRaw(s, makeRequest("SETUP", "6", {{"Transport", "control_port=6001;timing_port=70000"}}))) == 400);
    assert(statusOf(sendRaw(s, makeRequest("SETUP", "7", {{"Transport", "control_port=abc;timing_port=6002"}}))) == 400);
    assert(s.state() == ap::SessionState::Announced);
    assert(rec.setups == 0);

    // The same session then accepts a valid SETUP.
    assert(statusOf(sendRaw(s, makeRequest("SETUP", "8", {{"Transport", "control_port=6001;timing_port=6002"}}))) == 200);
    assert(s.state() == ap::SessionState::Setup);
    assert(rec.setups == 1);
  }

  // SET_PARAMETER: malformed DMAP is 400, empty DMAP is 400, unknown types and volume-less text are 200.
  {
    Recorder rec;
    ap::RaopSession s(makeConfig(), wire(rec));
    assert(statusOf(sendRaw(s, makeRequest("ANNOUNCE", "1", {}, sdpBody("", "")))) == 200);
    assert(statusOf(sendRaw(s, makeRequest("SETUP", "2", {{"Transport", "control_port=6001;timing_port=6002"}}))) == 200);

    std::string truncated;
    truncated.append("mlit", 4);
    appendBe32(truncated, 100);  // claims 100 bytes, only 3 follow
    truncated += "abc";
    assert(statusOf(sendRaw(s, makeRequest("SET_PARAMETER", "3", {{"Content-Type", "application/x-dmap-tagged"}},
                                            truncated))) == 400);
    assert(statusOf(sendRaw(s, makeRequest("SET_PARAMETER", "4", {{"Content-Type", "application/x-dmap-tagged"}}))) == 400);
    assert(rec.metas == 0);

    assert(statusOf(sendRaw(s, makeRequest("SET_PARAMETER", "5", {{"Content-Type", "text/parameters"}},
                                            "progress: 1-2-3\r\n"))) == 200);
    assert(rec.volumes == 0);
    assert(statusOf(sendRaw(s, makeRequest("SET_PARAMETER", "6", {{"Content-Type", "text/plain"}}, "hello"))) == 200);
    assert(rec.covers == 0);
    assert(s.state() == ap::SessionState::Setup);

    // FLUSH is not allowed before RECORD.
    assert(statusOf(sendRaw(s, makeRequest("FLUSH", "7"))) == 455);
    assert(rec.flushes == 0);
  }

  // Volume: out-of-range and mute values reach the callback, malformed ones do not.
  {
    Recorder rec;
    ap::RaopSession s(makeConfig(), wire(rec));
    assert(statusOf(sendRaw(s, makeRequest("ANNOUNCE", "1", {}, sdpBody("", "")))) == 200);
    assert(statusOf(sendRaw(s, makeRequest("SETUP", "2", {{"Transport", "control_port=6001;timing_port=6002"}}))) == 200);
    assert(statusOf(sendRaw(s, makeRequest("RECORD", "3"))) == 200);
    assert(statusOf(sendRaw(s, makeRequest("SET_PARAMETER", "4", {{"Content-Type", "text/parameters"}},
                                            "volume: loud\r\n"))) == 200);
    assert(rec.volumes == 0);
    assert(statusOf(sendRaw(s, makeRequest("SET_PARAMETER", "5", {{"Content-Type", "text/parameters"}},
                                            "volume: -144\r\n"))) == 200);
    assert(rec.volumes == 1);
    assert(rec.volume <= -143.9f);
    assert(statusOf(sendRaw(s, makeRequest("SET_PARAMETER", "6", {{"Content-Type", "text/parameters"}},
                                            "volume: 0\r\n"))) == 200);
    assert(rec.volumes == 2);
    assert(std::fabs(rec.volume) < 1e-4f);
  }

  // A null-callback session still runs the whole lifecycle without crashing.
  {
    ap::RaopSession s(makeConfig(), ap::SessionCallbacks{});
    assert(statusOf(sendRaw(s, makeRequest("ANNOUNCE", "1", {}, sdpBody("", "")))) == 200);
    assert(statusOf(sendRaw(s, makeRequest("SETUP", "2", {{"Transport", "control_port=6001;timing_port=6002"}}))) == 200);
    assert(statusOf(sendRaw(s, makeRequest("RECORD", "3"))) == 200);
    assert(statusOf(sendRaw(s, makeRequest("SET_PARAMETER", "4", {{"Content-Type", "image/none"}}))) == 200);
    assert(statusOf(sendRaw(s, makeRequest("TEARDOWN", "5"))) == 200);
    assert(s.closed());
  }
  std::printf("error paths (405, 455, 400, null callbacks): ok\n");
}

}  // namespace

int main() {
  TestRng rng;
  testOptionsAppleChallenge();
  testEncryptedLifecycle(rng);
  testUnencryptedAnnounce();
  testDacpHeaders();
  testDacpLatchOnlyOnAccepted();
  testErrorPaths(rng);
  std::printf("airplay_session_test: all passed\n");
  return 0;
}
