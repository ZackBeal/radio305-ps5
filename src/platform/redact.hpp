// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 ZackBeal
#pragma once
#include <cstddef>
#include <string>
#include <string_view>

namespace sr {

// Soloist's WebSocket error classes (L5-11): only the class reaches the log,
// never the server's text, a URL or a token.
enum class SoloistErr { Server, Parse, Auth, Unknown };

// <scheme>://<host>/<len=N> for an allowlisted cover host, else
// <unknown-host>/<len=N>. Credentials, paths and query strings never survive.
std::string redactUrl(std::string_view url);

const char* soloistErrName(SoloistErr err);

// UTF-8-safe display truncation: strips control bytes (except tab), replaces
// invalid UTF-8 bytes with '?', cuts at a codepoint boundary and appends
// U+2026 when truncated.
std::string redactTitle(std::string_view title, size_t max = 40);

}  // namespace sr
