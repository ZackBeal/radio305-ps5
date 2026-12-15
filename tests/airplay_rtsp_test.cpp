// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 ZackBeal
// airplay::rtsp: RTSP/1.0 request parsing and response building.
#include <cstdio>
#include <string>

#include "airplay/rtsp.hpp"

using namespace sr::airplay::rtsp;
static int g_fail = 0;
#define CHECK(c) \
  do { if (!(c)) { std::fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); ++g_fail; } } while (0)

static bool has(const std::string& s, const std::string& needle) {
  return s.find(needle) != std::string::npos;
}

int main() {
  // OPTIONS: method, target and version come through, body empty, and the
  // CSeq header is found case-insensitively.
  const std::string optionsReq =
      "OPTIONS rtsp://192.168.1.10/stream RTSP/1.0\r\n"
      "CSeq: 1\r\n"
      "User-Agent:  AirTunes/1.0 \t\r\n"
      "\r\n";
  const auto options = parseRequest(optionsReq);
  CHECK(options.has_value());
  CHECK(options && options->req.method == "OPTIONS");
  CHECK(options && options->req.target == "rtsp://192.168.1.10/stream");
  CHECK(options && options->req.version == "RTSP/1.0");
  CHECK(options && options->req.body.empty());
  CHECK(options && options->bytesConsumed == optionsReq.size());
  CHECK(options && options->req.header("CSeq") == "1");
  CHECK(options && options->req.header("cseq") == "1");
  CHECK(options && options->req.header("CSEQ") == "1");
  CHECK(options && options->req.header("User-Agent") == "AirTunes/1.0");  // value trimmed
  CHECK(options && options->req.header("NoSuchHeader") == "");

  // "*" is a valid request-target (the usual OPTIONS target).
  const auto star = parseRequest("OPTIONS * RTSP/1.0\r\nCSeq: 2\r\n\r\n");
  CHECK(star && star->req.method == "OPTIONS" && star->req.target == "*" && star->req.header("cseq") == "2");

  // LF-only line endings are accepted too.
  const auto lf = parseRequest("SETUP rtsp://192.168.1.10/stream RTSP/1.0\nTransport:/x\n\n");
  CHECK(lf && lf->req.method == "SETUP" && lf->req.target == "rtsp://192.168.1.10/stream" && lf->req.header("transport") == "/x");

  // ANNOUNCE with Content-Length: the body is exactly the SDP, and bytes past
  // it are not consumed (they belong to the caller's next request).
  const std::string sdp =
      "v=0\r\n"
      "o=- 0 0 IN IP4 192.168.1.10\r\n"
      "s=AirTunes\r\n"
      "c=IN IP4 192.168.1.10\r\n"
      "t=0 0\r\n"
      "m=audio 0 RTP/AVP 96\r\n"
      "a=rtpmap:96 AppleLossless\r\n";
  const std::string announceReq = "ANNOUNCE rtsp://192.168.1.10/stream RTSP/1.0\r\n" +
                                  std::string("Content-Type: application/sdp\r\n") +
                                  "CSeq: 3\r\n" +
                                  "Content-Length: " + std::to_string(sdp.size()) + "\r\n" +
                                  "\r\n" + sdp + "NEXT";
  const auto announce = parseRequest(announceReq);
  CHECK(announce.has_value());
  CHECK(announce && announce->req.method == "ANNOUNCE");
  CHECK(announce && announce->req.body == sdp);
  CHECK(announce && announce->req.body.size() == sdp.size());
  CHECK(announce && announce->bytesConsumed == announceReq.size() - 4);

  // Incomplete body (and incomplete headers): nullopt, the caller reads more.
  CHECK(!parseRequest("ANNOUNCE rtsp://h/stream RTSP/1.0\r\nContent-Length: 10\r\n\r\nabc"));
  CHECK(!parseRequest("OPTIONS * RTSP/1.0\r\nCSeq: 1\r\n"));
  CHECK(!parseRequest("OPTIONS * RTSP/1.0"));
  CHECK(!parseRequest(""));

  // Chunked transfer encoding is rejected (RTSP/1.0 does not chunk).
  CHECK(!parseRequest("ANNOUNCE rtsp://h/stream RTSP/1.0\r\nTransfer-Encoding: chunked\r\n\r\n0\r\n\r\n"));
  CHECK(!parseRequest("POST rtsp://h/stream RTSP/1.0\r\ntransfer-encoding: gzip, Chunked\r\nContent-Length: 3\r\n\r\nabc"));

  // Malformed request lines are rejected, including an empty request-target
  // and a version other than RTSP/1.0 (and headers without a colon).
  CHECK(!parseRequest("GARBAGE\r\n\r\n"));
  CHECK(!parseRequest("OPTIONS *\r\n\r\n"));
  CHECK(!parseRequest("OPTIONS * RTSP/1.0 EXTRA\r\n\r\n"));
  CHECK(!parseRequest("OPTIONS * HTTP/1.1\r\n\r\n"));
  CHECK(!parseRequest("OPTIONS  RTSP/1.0\r\n\r\n"));
  CHECK(!parseRequest("OPTIONS * RTSP/1.0\r\nNoColonHere\r\n\r\n"));
  CHECK(!parseRequest("ANNOUNCE rtsp://h/stream RTSP/1.0\r\nContent-Length: nope\r\n\r\n"));

  // header() keeps every header as sent and the first match wins.
  const auto dup = parseRequest(
      "OPTIONS * RTSP/1.0\r\n"
      "CSeq: 5\r\n"
      "cseq: 6\r\n"
      "Public: OPTIONS\r\n"
      "\r\n");
  CHECK(dup && dup->req.header("CSEQ") == "5");
  CHECK(dup && dup->req.headers.size() == 3);
  CHECK(dup && dup->req.headers[0].first == "CSeq" && dup->req.headers[1].first == "cseq");

  // buildResponse: status line, then the caller's headers, then Server, then
  // Content-Length matching the body, then a blank line and the body.
  const std::string resp = buildResponse(200, "OK", {{"CSeq", "7"}}, "hello");
  CHECK(has(resp, "RTSP/1.0 200 OK\r\nCSeq: 7\r\nServer: Radio305/0.1\r\nContent-Length: 5\r\n\r\n"));
  CHECK(resp.size() >= 5 && resp.substr(resp.size() - 5) == "hello");

  // Content-Length is emitted even for an empty body.
  const std::string empty = buildResponse(200, "OK", {}, "");
  CHECK(has(empty, "Server: Radio305/0.1\r\nContent-Length: 0\r\n\r\n"));
  CHECK(empty.size() >= 4 && empty.substr(empty.size() - 4) == "\r\n\r\n");

  // ok(): 200 OK, the given body, and CSeq before Content-Length.
  const std::string okResp = ok({{"CSeq", "42"}}, "payload");
  CHECK(has(okResp, "RTSP/1.0 200 OK\r\n"));
  CHECK(has(okResp, "CSeq: 42\r\n"));
  CHECK(has(okResp, "Content-Length: 7\r\n"));
  CHECK(okResp.find("CSeq: 42") < okResp.find("Content-Length:"));
  CHECK(okResp.size() >= 7 && okResp.substr(okResp.size() - 7) == "payload");
  CHECK(has(ok({{"CSeq", "1"}}), "Content-Length: 0\r\n"));  // body defaults to empty

  // The other conveniences: right status line, Server and Content-Length: 0.
  CHECK(has(notFound(), "RTSP/1.0 404 Not Found\r\n"));
  CHECK(has(notFound(), "Server: Radio305/0.1\r\nContent-Length: 0\r\n"));
  CHECK(has(methodNotAllowed(), "RTSP/1.0 405 Method Not Allowed\r\n"));
  CHECK(has(methodNotAllowed(),
            "Allow: OPTIONS, ANNOUNCE, SETUP, RECORD, PAUSE, FLUSH, TEARDOWN, GET_PARAMETER, SET_PARAMETER\r\n"));
  CHECK(has(methodNotAllowed("OPTIONS, SETUP"), "Allow: OPTIONS, SETUP\r\n"));

  std::printf("%s (%d failure(s))\n", g_fail ? "FAILED" : "ok", g_fail);
  return g_fail ? 1 : 0;
}
