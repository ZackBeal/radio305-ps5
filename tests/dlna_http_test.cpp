// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 ZackBeal
// dlna::http: server-side HTTP request parsing and response building.
#include <cstdio>
#include <string>

#include "dlna/http.hpp"

using namespace sr::dlna::http;
static int g_fail = 0;
#define CHECK(c) \
  do { if (!(c)) { std::fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); ++g_fail; } } while (0)

static bool has(const std::string& s, const std::string& needle) {
  return s.find(needle) != std::string::npos;
}

int main() {
  // A plain GET: method, target and version come through, body empty.
  const std::string getReq =
      "GET /AVTransport/control HTTP/1.1\r\n"
      "Host : example:7676\r\n"
      "User-Agent:  TestClient/1.0 \t\r\n"
      "\r\n";
  const auto get = parseRequest(getReq);
  CHECK(get.has_value());
  CHECK(get && get->req.method == "GET");
  CHECK(get && get->req.target == "/AVTransport/control");
  CHECK(get && get->req.version == "HTTP/1.1");
  CHECK(get && get->req.body.empty());
  CHECK(get && get->bytesConsumed == getReq.size());
  CHECK(get && get->req.header("Host") == "example:7676");
  CHECK(get && get->req.header("User-Agent") == "TestClient/1.0");  // value trimmed
  CHECK(get && get->req.header("NoSuchHeader") == "");

  // LF-only line endings are accepted too.
  const auto lfGet = parseRequest("GET /x HTTP/1.1\nHost: h\n\n");
  CHECK(lfGet && lfGet->req.method == "GET" && lfGet->req.target == "/x" && lfGet->req.header("host") == "h");

  // Leading blank lines are skipped; bytesConsumed still covers them.
  const std::string paddedReq = "\r\n" + getReq;
  const auto padded = parseRequest(paddedReq);
  CHECK(padded && padded->req.method == "GET" && padded->bytesConsumed == paddedReq.size());

  // A POST with Content-Length: body of exactly that length, and bytes past
  // it are not consumed (they belong to the caller's next request).
  const std::string body = "<s:Envelope/>";
  const std::string postReq = "POST /AVTransport/control HTTP/1.1\r\n" +
                              std::string("Content-Type: text/xml\r\n") +
                              "Content-Length: " + std::to_string(body.size()) + "\r\n" +
                              "\r\n" + body + "NEXT";
  const auto post = parseRequest(postReq);
  CHECK(post.has_value());
  CHECK(post && post->req.method == "POST");
  CHECK(post && post->req.body == body);
  CHECK(post && post->bytesConsumed == postReq.size() - 4);

  // Incomplete body: nullopt (the caller reads more and retries). The same
  // goes for a header block with no terminating empty line yet.
  CHECK(!parseRequest("POST /x HTTP/1.1\r\nContent-Length: 5\r\n\r\nabc"));
  CHECK(!parseRequest("GET /x HTTP/1.1\r\nHost: h\r\n"));
  CHECK(!parseRequest("GET /x HTTP/1.1"));
  CHECK(!parseRequest(""));

  // Chunked transfer encoding is rejected.
  CHECK(!parseRequest("POST /x HTTP/1.1\r\nTransfer-Encoding: chunked\r\nContent-Length: 3\r\n\r\nabc"));
  CHECK(!parseRequest("POST /x HTTP/1.1\r\ntransfer-encoding: gzip, Chunked\r\n\r\n0\r\n\r\n"));

  // Malformed request lines (and header lines without a colon) are rejected.
  CHECK(!parseRequest("GARBAGE\r\n\r\n"));
  CHECK(!parseRequest("GET /x\r\n\r\n"));
  CHECK(!parseRequest("GET /x HTTP/1.1 EXTRA\r\n\r\n"));
  CHECK(!parseRequest("GET /x FTP/1.0\r\n\r\n"));
  CHECK(!parseRequest("GET /x HTTP/1.1\r\nNoColonHere\r\n\r\n"));
  CHECK(!parseRequest("GET /x HTTP/1.1\r\nContent-Length: nope\r\n\r\n"));

  // Repeated Content-Length: identical values are deduped, conflicting ones rejected.
  const auto dupLen = parseRequest("POST /x HTTP/1.1\r\nContent-Length: 3\r\ncontent-length: 3\r\n\r\nabc");
  CHECK(dupLen && dupLen->req.body == "abc");
  CHECK(!parseRequest("POST /x HTTP/1.1\r\nContent-Length: 3\r\nContent-Length: 4\r\n\r\nabcd"));
  CHECK(!parseRequest("POST /x HTTP/1.1\r\nContent-Length: 3\r\nContent-Length: nope\r\n\r\nabc"));

  // header() is case-insensitive, keeps every header, and the first match wins.
  const auto dup = parseRequest(
      "SUBSCRIBE /upnp/event HTTP/1.1\r\n"
      "CALLBACK: <http://example:7676/notify>\r\n"
      "callback: <http://other/>\r\n"
      "NT: upnp:event\r\n"
      "\r\n");
  CHECK(dup && dup->req.header("Callback") == "<http://example:7676/notify>");
  CHECK(dup && dup->req.header("CALLBACK") == "<http://example:7676/notify>");
  CHECK(dup && dup->req.header("nt") == "upnp:event");
  CHECK(dup && dup->req.headers.size() == 3);

  // buildResponse: status line, Content-Length matching the body, the
  // Connection header, and the body verbatim at the end.
  const std::string resp = buildResponse(200, "OK", {{"Content-Type", "text/xml; charset=\"utf-8\""}}, "hello");
  CHECK(has(resp, "HTTP/1.1 200 OK\r\n"));
  CHECK(has(resp, "Content-Type: text/xml; charset=\"utf-8\"\r\n"));
  CHECK(has(resp, "Content-Length: 5\r\nConnection: close\r\n\r\n"));
  CHECK(resp.size() >= 5 && resp.substr(resp.size() - 5) == "hello");

  // Caller headers come first, in order, before Content-Length.
  const std::string ordered = buildResponse(204, "No Content", {{"Server", "radio305"}, {"X-Test", "1"}}, "");
  CHECK(has(ordered, "HTTP/1.1 204 No Content\r\nServer: radio305\r\nX-Test: 1\r\nContent-Length: 0\r\n"));

  // A header whose name or value holds CR/LF is dropped, never injected.
  const std::string injected = buildResponse(
      200, "OK", {{"X-Ok", "1"}, {"X-Bad", "a\r\nX-Evil: 1"}, {"X-Bad2\r\nX-Other", "2"}, {"X-Also", "b\nc"}}, "");
  CHECK(has(injected, "HTTP/1.1 200 OK\r\nX-Ok: 1\r\n"));
  CHECK(!has(injected, "X-Evil"));
  CHECK(!has(injected, "X-Other"));
  CHECK(!has(injected, "X-Bad"));
  CHECK(!has(injected, "X-Also"));

  // ok(): 200 with the charset content type.
  const std::string okResp = ok("text/xml", "<xml/>");
  CHECK(has(okResp, "HTTP/1.1 200 OK\r\n"));
  CHECK(has(okResp, "Content-Type: text/xml; charset=\"utf-8\"\r\n"));
  CHECK(has(okResp, "Content-Length: 6\r\n"));
  CHECK(okResp.size() >= 6 && okResp.substr(okResp.size() - 6) == "<xml/>");

  // The error conveniences: right status line, empty body.
  CHECK(has(notFound(), "HTTP/1.1 404 Not Found\r\n"));
  CHECK(has(notFound(), "Content-Length: 0\r\n"));
  CHECK(has(methodNotAllowed(), "HTTP/1.1 405 Method Not Allowed\r\n"));
  CHECK(has(internalError(), "HTTP/1.1 500 Internal Server Error\r\n"));

  std::printf("%s (%d failure(s))\n", g_fail ? "FAILED" : "ok", g_fail);
  return g_fail ? 1 : 0;
}
