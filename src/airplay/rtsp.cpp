// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 ZackBeal
#include "rtsp.hpp"

#include <cstddef>
#include <limits>

namespace sr::airplay::rtsp {
namespace {

bool isLws(char c) { return c == ' ' || c == '\t'; }

std::string_view trimLws(std::string_view s) {
  while (!s.empty() && isLws(s.front())) s.remove_prefix(1);
  while (!s.empty() && isLws(s.back())) s.remove_suffix(1);
  return s;
}

char asciiLower(char c) { return c >= 'A' && c <= 'Z' ? char(c - 'A' + 'a') : c; }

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

// Like parseRequest, but distinguishes an incomplete request (wait for more
// bytes) from malformed input (*malformed = true: answer 400 and close).
std::optional<ParseResult> parseRequestChecked(std::string_view buffer, bool* malformed) {
  if (malformed) *malformed = false;
  // Skip leading blank lines: the first non-blank line is the request line.
  std::optional<Line> requestLine;
  size_t pos = 0;
  while (!requestLine) {
    const std::optional<Line> line = nextLine(buffer, pos);
    if (!line) return std::nullopt;  // nothing (complete) yet
    pos = line->next;
    if (!line->text.empty()) requestLine = line;
  }

  // Request line: exactly three whitespace-separated tokens (an empty
  // request-target therefore shows up as only two tokens): the method, the
  // target, and exactly "RTSP/1.0".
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
  if (tokens.size() != 3 || tokens[2] != "RTSP/1.0" || tokens[0].empty() || tokens[1].empty()) {
    if (malformed) *malformed = true;
    return std::nullopt;
  }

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
    if (colon == std::string_view::npos) {
      if (malformed) *malformed = true;
      return std::nullopt;
    }
    const std::string_view name = trimLws(line->text.substr(0, colon));
    if (name.empty()) {
      if (malformed) *malformed = true;
      return std::nullopt;
    }
    for (const char c : name) {
      const auto uc = static_cast<unsigned char>(c);
      if (uc <= ' ' || uc == 0x7f) {
        if (malformed) *malformed = true;
        return std::nullopt;
      }
    }
    req.headers.emplace_back(std::string(name), std::string(trimLws(line->text.substr(colon + 1))));
  }
  const size_t headerEnd = pos;

  // Chunked transfer encoding is rejected: RTSP/1.0 does not chunk.
  for (const auto& h : req.headers) {
    if (equalsIgnoreCase(h.first, "Transfer-Encoding") && hasChunkedToken(h.second)) {
      if (malformed) *malformed = true;
      return std::nullopt;
    }
  }

  // Body: exactly Content-Length bytes if the header is present (the first
  // one wins); anything past that is left for the caller's next request.
  const std::string* contentLength = nullptr;
  for (const auto& h : req.headers) {
    if (equalsIgnoreCase(h.first, "Content-Length")) {
      contentLength = &h.second;
      break;
    }
  }
  if (!contentLength) {
    return ParseResult{std::move(req), headerEnd};
  }
  const std::optional<size_t> length = parseContentLength(*contentLength);
  if (!length) {
    if (malformed) *malformed = true;
    return std::nullopt;
  }
  if (buffer.size() - headerEnd < *length) return std::nullopt;  // body incomplete: read more and retry
  req.body = std::string(buffer.substr(headerEnd, *length));
  return ParseResult{std::move(req), headerEnd + *length};
}

std::optional<ParseResult> parseRequest(std::string_view buffer) {
  return parseRequestChecked(buffer, nullptr);
}

std::string buildResponse(int status,
                          std::string_view reason,
                          const std::vector<std::pair<std::string, std::string>>& headers,
                          std::string_view body) {
  std::string out = "RTSP/1.0 " + std::to_string(status) + " " + std::string(reason) + "\r\n";
  for (const auto& h : headers) {
    out += h.first + ": " + h.second + "\r\n";
  }
  out += "Server: Radio305/0.1\r\n";
  out += "Content-Length: " + std::to_string(body.size()) + "\r\n";
  out += "\r\n";
  if (!body.empty()) out.append(body.data(), body.size());
  return out;
}

std::string ok(const std::vector<std::pair<std::string, std::string>>& headers, std::string_view body) {
  return buildResponse(200, "OK", headers, body);
}

std::string notFound() { return buildResponse(404, "Not Found", {}, ""); }

std::string methodNotAllowed(std::string_view allowSetupRecordFlush) {
  return buildResponse(405, "Method Not Allowed", {{"Allow", std::string(allowSetupRecordFlush)}}, "");
}

}  // namespace sr::airplay::rtsp
