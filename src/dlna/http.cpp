// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 ZackBeal
#include "http.hpp"

#include <cstddef>
#include <limits>

namespace sr::dlna::http {
namespace {

bool isLws(char c) { return c == ' ' || c == '\t'; }

std::string_view trimLws(std::string_view s) {
  while (!s.empty() && isLws(s.front())) s.remove_prefix(1);
  while (!s.empty() && isLws(s.back())) s.remove_suffix(1);
  return s;
}

char asciiLower(char c) { return c >= 'A' && c <= 'Z' ? char(c - 'A' + 'a') : c; }

// A CR or LF would terminate the header line early and inject another header.
bool hasCrLf(std::string_view s) { return s.find_first_of("\r\n") != std::string_view::npos; }

bool equalsIgnoreCase(std::string_view a, std::string_view b) {
  if (a.size() != b.size()) return false;
  for (size_t i = 0; i < a.size(); ++i) {
    if (asciiLower(a[i]) != asciiLower(b[i])) return false;
  }
  return true;
}

// True if `value` lists the "chunked" token (comma-separated, case-insensitive).
bool hasChunkedToken(std::string_view value) {
  size_t pos = 0;
  while (pos <= value.size()) {
    const size_t comma = value.find(',', pos);
    const std::string_view token =
        trimLws(value.substr(pos, comma == std::string_view::npos ? std::string_view::npos : comma - pos));
    if (equalsIgnoreCase(token, "chunked")) return true;
    if (comma == std::string_view::npos) break;
    pos = comma + 1;
  }
  return false;
}

// Strict decimal Content-Length: digits only, no sign, no overflow.
std::optional<size_t> parseContentLength(std::string_view s) {
  if (s.empty()) return std::nullopt;
  size_t value = 0;
  for (const char c : s) {
    if (c < '0' || c > '9') return std::nullopt;
    const size_t digit = size_t(c - '0');
    if (value > (std::numeric_limits<size_t>::max() - digit) / 10) return std::nullopt;
    value = value * 10 + digit;
  }
  return value;
}

struct Line {
  std::string_view text;  // without the trailing '\n' (and a '\r' before it, if any)
  size_t next = 0;        // index just past the '\n'
};

// Next LF- or CRLF-terminated line at `pos`; nullopt if no '\n' has arrived yet.
std::optional<Line> nextLine(std::string_view buffer, size_t pos) {
  const size_t end = buffer.find('\n', pos);
  if (end == std::string_view::npos) return std::nullopt;
  std::string_view text = buffer.substr(pos, end - pos);
  if (!text.empty() && text.back() == '\r') text.remove_suffix(1);
  return Line{text, end + 1};
}

}  // namespace

std::string Request::header(std::string_view name) const {
  for (const auto& h : headers) {
    if (equalsIgnoreCase(h.first, name)) return h.second;
  }
  return "";
}

std::optional<ParseResult> parseRequest(std::string_view buffer) {
  // Skip leading blank lines: the first non-blank line is the request line.
  std::optional<Line> requestLine;
  size_t pos = 0;
  while (!requestLine) {
    const std::optional<Line> line = nextLine(buffer, pos);
    if (!line) return std::nullopt;  // nothing (complete) yet
    pos = line->next;
    if (!line->text.empty()) requestLine = line;
  }

  // Request line: exactly three whitespace-separated tokens, the last
  // starting with "HTTP/".
  std::vector<std::string_view> tokens;
  const std::string_view text = requestLine->text;
  size_t i = 0;
  while (i < text.size()) {
    while (i < text.size() && isLws(text[i])) ++i;
    if (i >= text.size()) break;
    const size_t begin = i;
    while (i < text.size() && !isLws(text[i])) ++i;
    tokens.push_back(text.substr(begin, i - begin));
  }
  if (tokens.size() != 3) return std::nullopt;
  if (tokens[2].substr(0, 5) != "HTTP/") return std::nullopt;
  if (tokens[1].empty()) return std::nullopt;

  Request req;
  req.method = std::string(tokens[0]);
  req.target = std::string(tokens[1]);
  req.version = std::string(tokens[2]);

  // Headers until an empty line.
  while (true) {
    const std::optional<Line> line = nextLine(buffer, pos);
    if (!line) return std::nullopt;  // header block incomplete
    pos = line->next;
    if (line->text.empty()) break;
    const size_t colon = line->text.find(':');
    if (colon == std::string_view::npos) return std::nullopt;
    const std::string_view name = trimLws(line->text.substr(0, colon));
    if (name.empty()) return std::nullopt;
    for (const char c : name) {
      const auto uc = static_cast<unsigned char>(c);
      if (uc <= ' ' || uc == 0x7f) return std::nullopt;
    }
    req.headers.emplace_back(std::string(name), std::string(trimLws(line->text.substr(colon + 1))));
  }
  const size_t headerEnd = pos;

  // Chunked transfer encoding is not supported.
  for (const auto& h : req.headers) {
    if (equalsIgnoreCase(h.first, "Transfer-Encoding") && hasChunkedToken(h.second)) return std::nullopt;
  }

  // Body: exactly Content-Length bytes if the header is present; anything
  // past that is left for the caller's next request. Repeated Content-Length
  // headers must agree (RFC 7230 section 3.3.2): identical values are deduped,
  // conflicting ones reject the request.
  std::optional<size_t> contentLength;
  for (const auto& h : req.headers) {
    if (!equalsIgnoreCase(h.first, "Content-Length")) continue;
    const std::optional<size_t> length = parseContentLength(h.second);
    if (!length) return std::nullopt;
    if (contentLength && *contentLength != *length) return std::nullopt;
    contentLength = length;
  }
  if (!contentLength) {
    return ParseResult{std::move(req), headerEnd};
  }
  if (buffer.size() - headerEnd < *contentLength) return std::nullopt;  // body incomplete: read more and retry
  req.body = std::string(buffer.substr(headerEnd, *contentLength));
  return ParseResult{std::move(req), headerEnd + *contentLength};
}

std::string buildResponse(int status,
                          std::string_view reason,
                          const std::vector<std::pair<std::string, std::string>>& headers,
                          std::string_view body) {
  std::string out = "HTTP/1.1 " + std::to_string(status) + " " + std::string(reason) + "\r\n";
  for (const auto& h : headers) {
    // Drop a header that could inject extra lines instead of emitting it.
    if (hasCrLf(h.first) || hasCrLf(h.second)) continue;
    out += h.first + ": " + h.second + "\r\n";
  }
  out += "Content-Length: " + std::to_string(body.size()) + "\r\n";
  out += "Connection: close\r\n";
  out += "\r\n";
  if (!body.empty()) out.append(body.data(), body.size());
  return out;
}

std::string ok(std::string_view contentType, std::string_view body) {
  return buildResponse(200, "OK", {{"Content-Type", std::string(contentType) + "; charset=\"utf-8\""}}, body);
}

std::string notFound() { return buildResponse(404, "Not Found", {}, ""); }

std::string methodNotAllowed() { return buildResponse(405, "Method Not Allowed", {}, ""); }

std::string internalError() { return buildResponse(500, "Internal Server Error", {}, ""); }

}  // namespace sr::dlna::http
