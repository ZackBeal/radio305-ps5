// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 ZackBeal
#pragma once
// Minimal RTSP/1.0 request parsing and response building for the AirPlay 1
// receiver: pure text functions, no sockets and no threads. RTSP/1.0 is
// HTTP/1.1-shaped (request line + headers + optional body); the caller owns
// the sockets and dispatches on Request::method.
#include <cstddef>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace sr::airplay::rtsp {

struct Request {
  std::string method;        // e.g. "ANNOUNCE" (uppercase as sent)
  std::string target;        // raw request-target, e.g. "rtsp://host/stream" or "*"
  std::string version;       // "RTSP/1.0"
  std::vector<std::pair<std::string, std::string>> headers;  // names as sent (not lowercased); values trimmed
  std::string body;          // exactly Content-Length bytes, if that header is present
  // Case-insensitive header lookup, first match wins; empty string if missing.
  std::string header(std::string_view name) const;
};

struct ParseResult {
  Request req;
  size_t bytesConsumed;
};

// Parse an RTSP/1.0 request from raw bytes. Returns the parsed request and
// the number of bytes consumed (request line + headers + body). Returns
// nullopt if the headers are incomplete, if the body is shorter than
// Content-Length, or on malformed input. Both LF and CRLF line endings are
// accepted inside the header block. Chunked transfer encoding is rejected
// (RTSP/1.0 does not chunk); an absent Content-Length means no body.
std::optional<ParseResult> parseRequest(std::string_view buffer);

// Build an RTSP/1.0 response. The caller echoes CSeq in `headers`.
// Headers are emitted in order: the caller's headers, then always
// "Server: Radio305/0.1", then always "Content-Length: <body size>".
// Header values are not escaped (the caller's responsibility).
std::string buildResponse(int status,
                          std::string_view reason,
                          const std::vector<std::pair<std::string, std::string>>& headers,
                          std::string_view body);

// Convenience wrappers:
std::string ok(const std::vector<std::pair<std::string, std::string>>& headers,
               std::string_view body = "");  // 200 "OK"
std::string notFound();                      // 404 "Not Found"
std::string methodNotAllowed(std::string_view allowSetupRecordFlush = "OPTIONS, ANNOUNCE, SETUP, RECORD, PAUSE, FLUSH, TEARDOWN, GET_PARAMETER, SET_PARAMETER");

}  // namespace sr::airplay::rtsp
