// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 ZackBeal
#pragma once
// TLS for net::httpGet (mbedTLS 3.6, SR_WITH_TLS): the server's certificate chain is checked
// against a CA bundle (PEM) and its name against the host; TLS 1.2 / 1.3.
#include <cstdint>
#include <string>
#include <vector>

namespace sr::net::tls {

// Runs one request over the connected socket fd and reads the reply until the server closes.
// false = handshake / certificate / I/O failure (why says which).
bool exchange(int fd, const std::string& host, const std::string& caFile, const std::string& request,
              std::vector<uint8_t>& reply, std::string& why);

}  // namespace sr::net::tls
