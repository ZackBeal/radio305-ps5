// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 ZackBeal
#pragma once
// Minimal HTTP/1.1 server-side request parsing and response building for
// the DLNA PoC: pure text functions, no sockets and no threads. (This is
// the server half; src/net/http.hpp is the unrelated HTTP client.)
#include <cstddef>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace sr::dlna::http {

struct Request {
  std::string method;        // "GET", "POST", "HEAD", "SUBSCRIBE", "UNSUBSCRIBE", "NOTIFY" (uppercase as sent)
  std::string target;        // raw request-target, e.g. "/AVTransport/control"
  std::string version;       // "HTTP/1.1"
  std::vector<std::pair<std::string, std::string>> headers;  // header name as sent (not lowercased); value trimmed
  std::string body;                                          // the message body (may be empty)
  // Case-insensitive header lookup; empty string if missing.
  std::string header(std::string_view name) const;
};

// Parse an HTTP request from raw bytes. Returns the parsed request and the
// number of bytes consumed (request line + headers + body). Returns nullopt
// if the headers aren't complete yet, if Content-Length is required but
// missing, or on malformed input (including repeated Content-Length headers
// with conflicting values). If Content-Length is present and the body
// is incomplete, also returns nullopt (caller should read more and retry).
// Chunked transfer encoding is NOT supported — reject it (nullopt).
struct ParseResult {
  Request req;
  size_t bytesConsumed;
};
std::optional<ParseResult> parseRequest(std::string_view buffer);

// Build an HTTP response. `headers` may contain Content-Type, SERVER, etc.
// A header whose name or value contains CR or LF is dropped (never emitted).
// Content-Length is set automatically from body.size(). The builder
// always emits HTTP/1.1, "Connection: close", and the given status line.
std::string buildResponse(int status,
                          std::string_view reason,
                          const std::vector<std::pair<std::string, std::string>>& headers,
                          std::string_view body);

// Convenience wrappers:
std::string ok(std::string_view contentType, std::string_view body);
std::string notFound();
std::string methodNotAllowed();
std::string internalError();

}  // namespace sr::dlna::http
