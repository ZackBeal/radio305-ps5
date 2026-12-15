// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 ZackBeal
#pragma once
// Streaming HTTP media fetcher for DLNA playback: given an http:// URL,
// send a GET and stream the response body to a callback in chunks, without
// ever holding the whole body in memory.
//
// This is a standalone client path on purpose: src/net/http.hpp only
// exposes a whole-body httpGet() (vector result, behind DNS/TLS helpers),
// with no streaming-body API to reuse. Here the socket work sits behind
// the Transport seam below, so MediaFetcher itself is pure logic and
// tests can feed it fake responses through a FakeTransport.
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>

namespace sr::dlna {

struct FetchStatus {
  int code = 0;              // HTTP status code (0 on any failure)
  std::string contentType;   // from the Content-Type header (lowercase), may be empty
  std::string contentTypeFull;  // trimmed raw Content-Type value, params kept
                                // (e.g. "audio/L16;rate=44100;channels=2"), may be empty
  int64_t contentLength = -1; // from Content-Length if present, else -1
};

// Transport for tests. The production impl talks to a real socket.
class Transport {
 public:
  virtual ~Transport() = default;
  // Open a TCP connection to host:port. Return a non-negative handle on success,
  // -1 on error. One connection at a time per MediaFetcher.
  virtual int connect(const std::string& host, int port) = 0;
  // Send bytes. Returns bytes written, or -1 on error.
  virtual int send(const void* data, size_t size) = 0;
  // Receive up to size bytes. Returns bytes read (0 = EOF), or -1 on error.
  virtual int recv(void* buf, size_t size) = 0;
  virtual void close() = 0;
  // Thread-safe. Can be called from any thread, concurrently with an in-flight
  // connect/send/recv or when no call is in progress. After cancel() the next
  // (and any in-flight) recv/send returns <=0 and connect() returns -1, until
  // the transport is reset by a new connect(). Does NOT close() the fd.
  virtual void cancel() = 0;
};

// Default production transport: real POSIX socket. Connect is non-blocking
// with a 5 s poll bound so it stays cancelable; the connected socket is
// blocking with 10 s send/recv timeouts.
std::unique_ptr<Transport> makePosixTransport();

class MediaFetcher {
 public:
  explicit MediaFetcher(std::unique_ptr<Transport> t);

  // Fetch `url` and stream the body to `onChunk`. Blocks until the body is
  // fully received or the stream fails. onChunk(ptr, size) is called many
  // times; it may return false to abort (a clean abort: ok stays true and
  // bytesReceived counts the chunk handed to that final call). A non-2xx
  // status with sound framing (e.g. 404) is still ok=true -- the caller
  // decides what to do with the code. On any failure ok=false and error is
  // set and status.code is 0, except a cancel() after the headers were
  // parsed, which keeps the parsed status. Transfer-Encoding: chunked
  // bodies are decoded and streamed chunk payload by payload.
  struct Result {
    FetchStatus status;
    int64_t bytesReceived = 0;
    bool ok = false;
    std::string error;
  };
  Result fetch(const std::string& url,
               const std::function<bool(const uint8_t*, size_t)>& onChunk);
  // As above, plus `onHeaders`: when non-empty it is invoked once after
  // the headers are parsed and before any body chunk is delivered. If it
  // returns false the fetch is a clean abort (ok=true, parsed status kept,
  // 0 body bytes delivered, transport closed).
  Result fetch(const std::string& url,
               const std::function<bool(const FetchStatus&)>& onHeaders,
               const std::function<bool(const uint8_t*, size_t)>& onChunk);
  // Thread-safe. Cancels an in-flight fetch(); ok is false and error is "canceled".
  void cancel();

 private:
  std::unique_ptr<Transport> transport_;
  std::atomic<bool> canceled_{false};
};

}  // namespace sr::dlna
