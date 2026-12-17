// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 ZackBeal
// airplay sdp: ANNOUNCE body parsing (rtpmap, fmtp, keys, session name).
#undef NDEBUG
#include <cassert>

#include "airplay/sdp.hpp"

int main() {
  using sr::airplay::SdpInfo;
  using sr::airplay::parseSdp;

  // Encrypted AppleLossless over CRLF, with every field populated.
  {
    const std::string body =
        "v=0\r\n"
        "o=iTunes 3412345678 0 IN IP4 192.168.1.2\r\n"
        "s=iTunes\r\n"
        "c=IN IP4 192.168.1.2\r\n"
        "t=0 0\r\n"
        "m=audio 0 RTP/AVP 96\r\n"
        "a=rtpmap:96 AppleLossless\r\n"
        "a=fmtp:96 352 0 16 40 10 14 2 255 0 0 44100\r\n"
        "a=aesiv:AAECAwQFBg==\r\n"
        "a=rsaaeskey:MIIDDwIBAAKC\r\n"
        "a=min-latency:11025\r\n";
    SdpInfo info;
    assert(parseSdp(body, info));
    assert(info.payloadType == 96);
    assert(info.codec == "AppleLossless");
    assert(info.sampleRate == 44100);
    assert(info.channels == 2);
    assert(info.alac.frameLength == 352);
    assert(info.alac.compatVersion == 0);
    assert(info.alac.bitDepth == 16);
    assert(info.alac.pb == 40);
    assert(info.alac.mb == 10);
    assert(info.alac.kb == 14);
    assert(info.alac.channels == 2);
    assert(info.alac.maxRun == 255);
    assert(info.alac.maxFrameBytes == 0);
    assert(info.alac.avgBitRate == 0);
    assert(info.alac.sampleRate == 44100);
    assert(info.alac.valid);
    assert(info.rsaaeskeyB64 == "MIIDDwIBAAKC");
    assert(info.aesivB64 == "AAECAwQFBg==");
    assert(info.encrypted);
    assert(info.minLatencySamples == 11025);
    assert(info.sessionName == "iTunes");
  }

  // Unencrypted L16: rate and channels come from the rtpmap token and the
  // ALAC params stay at their (invalid) defaults.
  {
    const std::string body =
        "v=0\r\n"
        "s=Radio305\r\n"
        "m=audio 0 RTP/AVP 97\r\n"
        "a=rtpmap:97 L16/48000/1\r\n";
    SdpInfo info;
    assert(parseSdp(body, info));
    assert(info.payloadType == 97);
    assert(info.codec == "L16");
    assert(info.sampleRate == 48000);
    assert(info.channels == 1);
    assert(!info.alac.valid);
    assert(info.rsaaeskeyB64.empty());
    assert(info.aesivB64.empty());
    assert(!info.encrypted);
    assert(info.minLatencySamples == 0);
    assert(info.sessionName == "Radio305");
  }

  // LF-only line endings, plus stray surrounding whitespace on lines.
  {
    const std::string body =
        "  s=Spaced Name  \n"
        "a=rtpmap:96   AppleLossless\n"
        " a=fmtp:96 352 0 16 40 10 14 2 255 1024 64000 44100 \n"
        "a=min-latency: 512 \n";
    SdpInfo info;
    assert(parseSdp(body, info));
    assert(info.codec == "AppleLossless");
    assert(info.alac.maxFrameBytes == 1024);
    assert(info.alac.avgBitRate == 64000);
    assert(info.alac.valid);
    assert(!info.encrypted);
    assert(info.minLatencySamples == 512);
    assert(info.sessionName == "Spaced Name");
  }

  // Partial encryption is rejected on either side.
  {
    const std::string rsaOnly =
        "a=rtpmap:96 AppleLossless\r\n"
        "a=fmtp:96 352 0 16 40 10 14 2 255 0 0 44100\r\n"
        "a=rsaaeskey:MIIDDwIBAAKC\r\n";
    const std::string ivOnly =
        "a=rtpmap:96 AppleLossless\r\n"
        "a=fmtp:96 352 0 16 40 10 14 2 255 0 0 44100\r\n"
        "a=aesiv:AAECAwQFBg==\r\n";
    SdpInfo info;
    assert(!parseSdp(rsaOnly, info));
    assert(!parseSdp(ivOnly, info));
  }

  // Bad fmtp for AppleLossless: too few fields, a non-numeric field,
  // too many fields, and a missing fmtp line are all rejected.
  {
    const std::string tooFew =
        "a=rtpmap:96 AppleLossless\r\n"
        "a=fmtp:96 352 0 16 40 10 14 2 255 0 0\r\n";
    const std::string nonNumeric =
        "a=rtpmap:96 AppleLossless\r\n"
        "a=fmtp:96 352 0 16 forty 10 14 2 255 0 0 44100\r\n";
    const std::string tooMany =
        "a=rtpmap:96 AppleLossless\r\n"
        "a=fmtp:96 352 0 16 40 10 14 2 255 0 0 44100 7\r\n";
    const std::string missing = "a=rtpmap:96 AppleLossless\r\n";
    SdpInfo info;
    assert(!parseSdp(tooFew, info));
    assert(!parseSdp(nonNumeric, info));
    assert(!parseSdp(tooMany, info));
    assert(!parseSdp(missing, info));
  }

  // Unknown lines are ignored, and a missing or unknown rtpmap fails.
  {
    const std::string body =
        "v=0\r\n"
        "x=unknown=thing\r\n"
        "a=rtpmap:96 L16/44100/2\r\n"
        "a=some-unknown-attribute:whatever\r\n"
        "m=audio 0 RTP/AVP 96\r\n"
        "\r\n"
        "trailing junk\r\n";
    SdpInfo info;
    assert(parseSdp(body, info));
    assert(info.codec == "L16");
    assert(info.sampleRate == 44100);
    assert(info.channels == 2);

    const std::string noRtpmap = "s=iTunes\r\na=fmtp:96 352 0 16 40 10 14 2 255 0 0 44100\r\n";
    const std::string badCodec = "a=rtpmap:96 opus/48000/2\r\n";
    const std::string badL16 = "a=rtpmap:96 L16/44100\r\n";
    SdpInfo rejected;
    assert(!parseSdp(noRtpmap, rejected));
    assert(!parseSdp(badCodec, rejected));
    assert(!parseSdp(badL16, rejected));
    assert(!parseSdp("", rejected));
  }

  // Out-of-range rate, channels, frameLength and bitDepth are rejected
  // for both L16 and AppleLossless; boundary values are accepted.
  {
    const std::string l16RateLow = "a=rtpmap:97 L16/1/2\r\n";
    const std::string l16Rate7999 = "a=rtpmap:97 L16/7999/2\r\n";
    const std::string l16RateHigh = "a=rtpmap:97 L16/192001/2\r\n";
    const std::string l16Chan0 = "a=rtpmap:97 L16/44100/0\r\n";
    const std::string l16Chan3 = "a=rtpmap:97 L16/44100/3\r\n";
    const std::string l16Bounds = "a=rtpmap:97 L16/8000/1\r\n";
    const std::string l16Bounds2 = "a=rtpmap:97 L16/192000/2\r\n";
    SdpInfo info;
    assert(!parseSdp(l16RateLow, info));
    assert(!parseSdp(l16Rate7999, info));
    assert(!parseSdp(l16RateHigh, info));
    assert(!parseSdp(l16Chan0, info));
    assert(!parseSdp(l16Chan3, info));
    assert(parseSdp(l16Bounds, info));
    assert(parseSdp(l16Bounds2, info));

    const std::string alBase = "a=rtpmap:96 AppleLossless\r\n";
    const std::string alFrame0 = alBase + "a=fmtp:96 0 0 16 40 10 14 2 255 0 0 44100\r\n";
    const std::string alFrameBig = alBase + "a=fmtp:96 4097 0 16 40 10 14 2 255 0 0 44100\r\n";
    const std::string alBit8 = alBase + "a=fmtp:96 352 0 8 40 10 14 2 255 0 0 44100\r\n";
    const std::string alBit20 = alBase + "a=fmtp:96 352 0 20 40 10 14 2 255 0 0 44100\r\n";
    const std::string alChan0 = alBase + "a=fmtp:96 352 0 16 40 10 14 0 255 0 0 44100\r\n";
    const std::string alChan3 = alBase + "a=fmtp:96 352 0 16 40 10 14 3 255 0 0 44100\r\n";
    const std::string alRateLow = alBase + "a=fmtp:96 352 0 16 40 10 14 2 255 0 0 7999\r\n";
    const std::string alRateHigh = alBase + "a=fmtp:96 352 0 16 40 10 14 2 255 0 0 192001\r\n";
    const std::string alBounds = alBase + "a=fmtp:96 1 0 24 40 10 14 1 255 0 0 8000\r\n";
    const std::string alBounds2 = alBase + "a=fmtp:96 4096 0 16 40 10 14 2 255 0 0 192000\r\n";
    assert(!parseSdp(alFrame0, info));
    assert(!parseSdp(alFrameBig, info));
    assert(!parseSdp(alBit8, info));
    assert(!parseSdp(alBit20, info));
    assert(!parseSdp(alChan0, info));
    assert(!parseSdp(alChan3, info));
    assert(!parseSdp(alRateLow, info));
    assert(!parseSdp(alRateHigh, info));
    assert(parseSdp(alBounds, info));
    assert(parseSdp(alBounds2, info));
  }

  // Several rtpmap lines: the first supported one advertised by m= wins,
  // an unsupported earlier rtpmap does not shadow it.
  {
    const std::string body =
        "m=audio 0 RTP/AVP 96 97\r\n"
        "a=rtpmap:96 opus/48000/2\r\n"
        "a=rtpmap:97 L16/44100/2\r\n";
    SdpInfo info;
    assert(parseSdp(body, info));
    assert(info.payloadType == 97);
    assert(info.codec == "L16");
    assert(info.sampleRate == 44100);
    assert(info.channels == 2);

    const std::string notAdvertised =
        "m=audio 0 RTP/AVP 96\r\n"
        "a=rtpmap:97 L16/44100/2\r\n";
    SdpInfo rejected;
    assert(!parseSdp(notAdvertised, rejected));
  }

  // An invalid fmtp line for the chosen payload type is skipped in favour
  // of a later valid one.
  {
    const std::string body =
        "a=rtpmap:96 AppleLossless\r\n"
        "a=fmtp:96 352 0 16 forty 10 14 2 255 0 0 44100\r\n"
        "a=fmtp:96 352 0 16 40 10 14 2 255 0 0 44100\r\n";
    SdpInfo info;
    assert(parseSdp(body, info));
    assert(info.alac.valid);
    assert(info.alac.sampleRate == 44100);
  }

  return 0;
}
