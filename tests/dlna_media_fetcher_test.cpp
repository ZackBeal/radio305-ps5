// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 ZackBeal
// dlna::MediaFetcher: streaming HTTP GET over a fake Transport.
#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <functional>
#include <memory>
#include <string>

#include "dlna/media_fetcher.hpp"

using namespace sr::dlna;
static int g_fail = 0;
#define CHECK(c) \
  do { if (!(c)) { std::fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); ++g_fail; } } while (0)

static bool has(const std::string& s, const std::string& needle) {
  return s.find(needle) != std::string::npos;
}

// Records connect/send, serves a pre-canned response `recvLimit` bytes at
// a time (0 = as much as the caller asks for), then EOF.
class FakeTransport : public Transport {
 public:
  std::string response;
  size_t pos = 0;
  size_t recvLimit = 0;
  size_t sendLimit = 0;  // 0 = accept everything at once
  int connectResult = 0;
  bool canceled = false;

  std::string connectedHost;
  int connectedPort = -1;
  int connectCalls = 0;
  std::string sent;
  int closeCalls = 0;

  int connect(const std::string& host, int port) override {
    ++connectCalls;
    connectedHost = host;
    connectedPort = port;
    canceled = false;  // a new connect resets a previous cancel
    return connectResult;
  }
  int send(const void* data, size_t size) override {
    if (canceled) return -1;
    const size_t n = sendLimit ? std::min(sendLimit, size) : size;
    sent.append(static_cast<const char*>(data), n);
    return static_cast<int>(n);
  }
  int recv(void* buf, size_t size) override {
    if (canceled) return -1;
    if (pos >= response.size()) return 0;
    size_t n = std::min(size, response.size() - pos);
    if (recvLimit) n = std::min(n, recvLimit);
    std::memcpy(buf, response.data() + pos, n);
    pos += n;
    return static_cast<int>(n);
  }
  void close() override { ++closeCalls; }
  void cancel() override { canceled = true; }
};

static std::function<bool(const uint8_t*, size_t)> collector(std::string& sink) {
  return [&sink](const uint8_t* p, size_t n) {
    sink.append(reinterpret_cast<const char*>(p), n);
    return true;
  };
}

int main() {
  // The plain case: 200, Content-Length, body streamed to the callback.
  {
    auto fake = std::make_unique<FakeTransport>();
    fake->response = "HTTP/1.1 200 OK\r\nContent-Length: 10\r\nContent-Type: audio/wav\r\n\r\n0123456789";
    fake->sendLimit = 5;  // partial writes: fetch must loop over send()
    FakeTransport* raw = fake.get();
    MediaFetcher fetcher(std::move(fake));
    std::string got;
    const auto r = fetcher.fetch("http://example.com/file.wav", collector(got));
    CHECK(r.ok);
    CHECK(r.error.empty());
    CHECK(r.status.code == 200);
    CHECK(r.status.contentType == "audio/wav");
    CHECK(r.status.contentLength == 10);
    CHECK(got == "0123456789");
    CHECK(r.bytesReceived == 10);
    CHECK(raw->connectCalls == 1);
    CHECK(raw->connectedHost == "example.com");
    CHECK(raw->connectedPort == 80);
    CHECK(raw->sent == "GET /file.wav HTTP/1.1\r\n"
                       "Host: example.com\r\n"
                       "User-Agent: Radio305/0.1\r\n"
                       "Accept: */*\r\n"
                       "Connection: close\r\n\r\n");
    CHECK(raw->closeCalls == 1);
  }

  // 404 is a successful fetch with code 404 (the caller decides); the
  // error body is still streamed.
  {
    auto fake = std::make_unique<FakeTransport>();
    fake->response = "HTTP/1.1 404 Not Found\r\nContent-Length: 4\r\n\r\nnope";
    FakeTransport* raw = fake.get();
    MediaFetcher fetcher(std::move(fake));
    std::string got;
    const auto r = fetcher.fetch("http://example.com/missing.wav", collector(got));
    CHECK(r.ok);
    CHECK(r.status.code == 404);
    CHECK(got == "nope");
    CHECK(r.bytesReceived == 4);
    CHECK(raw->closeCalls == 1);
  }

  // An explicit port reaches the transport (and the Host header).
  {
    auto fake = std::make_unique<FakeTransport>();
    fake->response = "HTTP/1.1 200 OK\r\nContent-Length: 0\r\n\r\n";
    FakeTransport* raw = fake.get();
    MediaFetcher fetcher(std::move(fake));
    std::string got;
    const auto r = fetcher.fetch("http://example.com:8080/x", collector(got));
    CHECK(r.ok);
    CHECK(raw->connectedHost == "example.com");
    CHECK(raw->connectedPort == 8080);
    CHECK(has(raw->sent, "GET /x HTTP/1.1\r\n"));
    CHECK(has(raw->sent, "Host: example.com:8080\r\n"));
  }

  // Header names are case-insensitive; the Content-Type value is cut at
  // ';', trimmed and lowercased.
  {
    auto fake = std::make_unique<FakeTransport>();
    fake->response = "HTTP/1.1 200 OK\r\ncontent-length: 3\r\ncontent-type: Audio/WAV ; charset=binary\r\n\r\nabc";
    MediaFetcher fetcher(std::move(fake));
    std::string got;
    const auto r = fetcher.fetch("http://example.com/a.wav", collector(got));
    CHECK(r.ok);
    CHECK(r.status.contentType == "audio/wav");
    CHECK(r.status.contentLength == 3);
    CHECK(got == "abc");
  }

  // https (and anything that is not http://...) never touches the transport.
  {
    auto fake = std::make_unique<FakeTransport>();
    FakeTransport* raw = fake.get();
    MediaFetcher fetcher(std::move(fake));
    std::string got;
    const auto r = fetcher.fetch("https://example.com/file.wav", collector(got));
    CHECK(!r.ok);
    CHECK(has(r.error, "unsupported"));
    CHECK(r.status.code == 0);
    CHECK(r.bytesReceived == 0);
    CHECK(raw->connectCalls == 0);
    const auto bare = fetcher.fetch("example.com/file.wav", collector(got));
    CHECK(!bare.ok);
    CHECK(has(bare.error, "unsupported"));
    CHECK(raw->connectCalls == 0);
  }

  // Chunked decoding: multiple chunks streamed to the callback.
  {
    auto fake = std::make_unique<FakeTransport>();
    fake->response =
        "HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\nContent-Type: audio/wav\r\n\r\n"
        "5\r\nhello\r\n6\r\n world\r\n0\r\n\r\n";
    FakeTransport* raw = fake.get();
    MediaFetcher fetcher(std::move(fake));
    std::string got;
    const auto r = fetcher.fetch("http://example.com/file.wav", collector(got));
    CHECK(r.ok);
    CHECK(r.status.code == 200);
    CHECK(r.status.contentType == "audio/wav");
    CHECK(got == "hello world");
    CHECK(r.bytesReceived == 11);
    CHECK(raw->closeCalls == 1);
  }

  // Chunk extensions are ignored and trailers run to a blank line.
  {
    auto fake = std::make_unique<FakeTransport>();
    fake->response =
        "HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\n\r\n"
        "3;foo=bar\r\nabc\r\n2;x=y;z\r\nde\r\n0;done=yes\r\nX-Trailer: 1\r\nAnother: two\r\n\r\n";
    MediaFetcher fetcher(std::move(fake));
    std::string got;
    const auto r = fetcher.fetch("http://example.com/file.wav", collector(got));
    CHECK(r.ok);
    CHECK(got == "abcde");
    CHECK(r.bytesReceived == 5);
  }

  // 1-byte chunks with 1-byte recv() splits: size lines, payload, CRLF
  // terminators and trailers all arrive piecemeal.
  {
    auto fake = std::make_unique<FakeTransport>();
    fake->response =
        "HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\n\r\n"
        "1\r\na\r\n1\r\nb\r\n1\r\nc\r\n0\r\nT: x\r\n\r\n";
    fake->recvLimit = 1;
    MediaFetcher fetcher(std::move(fake));
    std::string got;
    const auto r = fetcher.fetch("http://example.com/file.wav", collector(got));
    CHECK(r.ok);
    CHECK(got == "abc");
    CHECK(r.bytesReceived == 3);
  }

  // LF-only chunk framing is accepted too.
  {
    auto fake = std::make_unique<FakeTransport>();
    fake->response = "HTTP/1.1 200 OK\nTransfer-Encoding: chunked\n\n3\nabc\n0\n\n";
    MediaFetcher fetcher(std::move(fake));
    std::string got;
    const auto r = fetcher.fetch("http://example.com/file.wav", collector(got));
    CHECK(r.ok);
    CHECK(got == "abc");
  }

  // A malformed chunk-size line is a bad chunked encoding.
  {
    auto fake = std::make_unique<FakeTransport>();
    fake->response =
        "HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\n\r\nZ\r\nabc\r\n0\r\n\r\n";
    MediaFetcher fetcher(std::move(fake));
    std::string got;
    const auto r = fetcher.fetch("http://example.com/file.wav", collector(got));
    CHECK(!r.ok);
    CHECK(has(r.error, "bad chunked"));
    CHECK(r.status.code == 0);
    CHECK(got.empty());
  }

  // Truncated chunk payload (EOF before the promised bytes): pieces
  // already delivered stay delivered.
  {
    auto fake = std::make_unique<FakeTransport>();
    fake->response =
        "HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\n\r\n5\r\nabc";
    MediaFetcher fetcher(std::move(fake));
    std::string got;
    const auto r = fetcher.fetch("http://example.com/file.wav", collector(got));
    CHECK(!r.ok);
    CHECK(has(r.error, "EOF"));
    CHECK(r.status.code == 0);
    CHECK(got == "abc");
    CHECK(r.bytesReceived == 3);
  }

  // Truncated second chunk: the first chunk was already delivered.
  {
    auto fake = std::make_unique<FakeTransport>();
    fake->response =
        "HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\n\r\n3\r\nabc\r\n5\r\nxy";
    MediaFetcher fetcher(std::move(fake));
    std::string got;
    const auto r = fetcher.fetch("http://example.com/file.wav", collector(got));
    CHECK(!r.ok);
    CHECK(has(r.error, "EOF"));
    CHECK(got == "abcxy");
    CHECK(r.bytesReceived == 5);
  }

  // Clean abort from onChunk inside a chunked body: ok stays true and
  // reading stops where the callback stopped.
  {
    auto fake = std::make_unique<FakeTransport>();
    fake->response =
        "HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\n\r\n3\r\nabc\r\n3\r\ndef\r\n0\r\n\r\n";
    fake->recvLimit = 2;
    FakeTransport* raw = fake.get();
    MediaFetcher fetcher(std::move(fake));
    std::string got;
    const auto r = fetcher.fetch("http://example.com/file.wav",
                                 [&got](const uint8_t* p, size_t n) {
                                   got.append(reinterpret_cast<const char*>(p), n);
                                   return false;
                                 });
    CHECK(r.ok);
    CHECK(!got.empty());
    CHECK(got.size() < 6);
    CHECK(r.bytesReceived == static_cast<int64_t>(got.size()));
    CHECK(raw->closeCalls == 1);
  }

  // cancel() mid-chunk: parsed status survives, the rest never arrives.
  {
    auto fake = std::make_unique<FakeTransport>();
    fake->response =
        "HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\nContent-Type: audio/mpeg\r\n\r\n"
        "10\r\n0123456789abcdef\r\n0\r\n\r\n";
    fake->recvLimit = 2;
    FakeTransport* raw = fake.get();
    MediaFetcher fetcher(std::move(fake));
    std::string got;
    int chunks = 0;
    const auto r = fetcher.fetch("http://example.com/stream.mp3",
      [&](const uint8_t* p, size_t n) {
        got.append(reinterpret_cast<const char*>(p), n);
        if (++chunks == 3) {
          raw->canceled = true;  // simulate another thread
          fetcher.cancel();
        }
        return true;
      });
    CHECK(!r.ok);
    CHECK(r.error == "canceled");
    CHECK(r.status.code == 200);
    CHECK(got.size() < 16);
    CHECK(r.bytesReceived == static_cast<int64_t>(got.size()));
  }

  // Content-Type params survive in contentTypeFull while contentType is
  // the stripped lowercase media type.
  {
    auto fake = std::make_unique<FakeTransport>();
    fake->response =
        "HTTP/1.1 200 OK\r\nContent-Length: 3\r\nContent-Type: audio/L16;rate=44100;channels=2\r\n\r\nabc";
    MediaFetcher fetcher(std::move(fake));
    std::string got;
    const auto r = fetcher.fetch("http://example.com/raw.wav", collector(got));
    CHECK(r.ok);
    CHECK(r.status.contentType == "audio/l16");
    CHECK(r.status.contentTypeFull == "audio/L16;rate=44100;channels=2");
    CHECK(got == "abc");
  }

  // onHeaders runs once, after parsing and before any body byte, and
  // returning true lets the (chunked) body stream as usual.
  {
    auto fake = std::make_unique<FakeTransport>();
    fake->response =
        "HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\nContent-Type: audio/wav\r\n\r\n"
        "5\r\nhello\r\n0\r\n\r\n";
    MediaFetcher fetcher(std::move(fake));
    std::string got;
    bool headersCalled = false;
    size_t gotAtHeaders = 999;
    int codeAtHeaders = 0;
    std::string typeAtHeaders;
    const auto r = fetcher.fetch("http://example.com/file.wav",
      [&](const FetchStatus& st) {
        headersCalled = true;
        gotAtHeaders = got.size();
        codeAtHeaders = st.code;
        typeAtHeaders = st.contentType;
        return true;
      },
      collector(got));
    CHECK(r.ok);
    CHECK(headersCalled);
    CHECK(gotAtHeaders == 0);
    CHECK(codeAtHeaders == 200);
    CHECK(typeAtHeaders == "audio/wav");
    CHECK(got == "hello");
  }

  // onHeaders returning false is a clean abort: status kept, ok true,
  // transport closed, no body byte delivered.
  {
    auto fake = std::make_unique<FakeTransport>();
    fake->response =
        "HTTP/1.1 200 OK\r\nContent-Length: 10\r\nContent-Type: audio/wav\r\n\r\n0123456789";
    FakeTransport* raw = fake.get();
    MediaFetcher fetcher(std::move(fake));
    std::string got;
    int headerCalls = 0;
    const auto r = fetcher.fetch("http://example.com/file.wav",
      [&](const FetchStatus& st) {
        ++headerCalls;
        CHECK(st.code == 200);
        CHECK(st.contentLength == 10);
        return false;
      },
      collector(got));
    CHECK(r.ok);
    CHECK(headerCalls == 1);
    CHECK(r.status.code == 200);
    CHECK(r.status.contentType == "audio/wav");
    CHECK(r.bytesReceived == 0);
    CHECK(got.empty());
    CHECK(raw->closeCalls == 1);
  }

  // The callback aborting mid-body stops the reading: ok stays true and
  // bytesReceived is exactly what the callback consumed.
  {
    auto fake = std::make_unique<FakeTransport>();
    fake->response = "HTTP/1.1 200 OK\r\nContent-Length: 10\r\nContent-Type: audio/wav\r\n\r\n0123456789";
    fake->recvLimit = 7;  // small pieces, so the abort lands mid-body
    FakeTransport* raw = fake.get();
    MediaFetcher fetcher(std::move(fake));
    std::string got;
    const auto r = fetcher.fetch("http://example.com/file.wav",
                                 [&got](const uint8_t* p, size_t n) {
                                   got.append(reinterpret_cast<const char*>(p), n);
                                   return got.size() < 3;  // false on the first piece
                                 });
    CHECK(r.ok);
    CHECK(!got.empty());
    CHECK(r.bytesReceived == static_cast<int64_t>(got.size()));
    CHECK(r.bytesReceived < 10);
    CHECK(raw->pos < raw->response.size());  // stopped reading
    CHECK(raw->closeCalls == 1);
  }

  // No Content-Length: the body runs until EOF, headers arriving in
  // pieces along the way.
  {
    auto fake = std::make_unique<FakeTransport>();
    fake->response = "HTTP/1.1 200 OK\r\nContent-Type: audio/wav\r\n\r\nhello world";
    fake->recvLimit = 5;
    MediaFetcher fetcher(std::move(fake));
    std::string got;
    const auto r = fetcher.fetch("http://example.com/stream.wav", collector(got));
    CHECK(r.ok);
    CHECK(r.status.code == 200);
    CHECK(r.status.contentLength == -1);
    CHECK(got == "hello world");
    CHECK(r.bytesReceived == 11);
  }

  // Fewer body bytes than Content-Length promised, then EOF: truncated.
  {
    auto fake = std::make_unique<FakeTransport>();
    fake->response = "HTTP/1.1 200 OK\r\nContent-Length: 10\r\n\r\nabc";
    MediaFetcher fetcher(std::move(fake));
    std::string got;
    const auto r = fetcher.fetch("http://example.com/short.wav", collector(got));
    CHECK(!r.ok);
    CHECK(has(r.error, "EOF"));
    CHECK(r.status.code == 0);
    CHECK(r.bytesReceived == 3);
    CHECK(got == "abc");
  }

  // A failed connect is a plain failure, nothing sent.
  {
    auto fake = std::make_unique<FakeTransport>();
    fake->response = "HTTP/1.1 200 OK\r\nContent-Length: 0\r\n\r\n";
    fake->connectResult = -1;
    FakeTransport* raw = fake.get();
    MediaFetcher fetcher(std::move(fake));
    std::string got;
    const auto r = fetcher.fetch("http://example.com/file.wav", collector(got));
    CHECK(!r.ok);
    CHECK(has(r.error, "connect"));
    CHECK(r.status.code == 0);
    CHECK(raw->sent.empty());
  }

  // cancel() from another "thread" aborts fetch() with ok=false, error "canceled".
  {
    auto fake = std::make_unique<FakeTransport>();
    fake->response = "HTTP/1.1 200 OK\r\nContent-Length: 1000\r\nContent-Type: audio/mpeg\r\n\r\n";
    fake->response.append(1000, 'x');
    fake->recvLimit = 16;  // many recv calls, so we can cancel mid-stream
    FakeTransport* raw = fake.get();
    MediaFetcher fetcher(std::move(fake));
    std::string got;
    int chunks = 0;
    auto r = fetcher.fetch("http://example.com/stream.mp3",
      [&](const uint8_t* p, size_t n) {
        got.append(reinterpret_cast<const char*>(p), n);
        if (++chunks == 3) {
          raw->canceled = true;  // simulate another thread
          fetcher.cancel();      // (also sets MediaFetcher's own flag)
        }
        return true;
      });
    CHECK(!r.ok);
    CHECK(r.error == "canceled");
    CHECK(r.status.code == 200);  // headers were fully parsed before cancel
    CHECK(got.size() < 1000);     // did not receive the whole body
  }

  std::printf("%s (%d failure(s))\n", g_fail ? "FAILED" : "ok", g_fail);
  return g_fail ? 1 : 0;
}
