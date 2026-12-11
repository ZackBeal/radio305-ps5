// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 ZackBeal
#pragma once
#include <cstdarg>
#include <string>

namespace sr {

// Persistent state dir. Credentials live here (chmod 600), never audio.
#ifdef SR_PS5
inline constexpr const char* kDataDir = "/data/radio305";
#else
inline constexpr const char* kDataDir = "./.radio305";
#endif

void logf(const char* fmt, ...) __attribute__((format(printf, 1, 2)));
void notify(const std::string& msg);  // PS5 toast; stderr on host
bool ensureDir(const char* path);
bool readFile(const std::string& path, std::string& out);
bool writeFilePrivate(const std::string& path, const std::string& data);

}  // namespace sr
