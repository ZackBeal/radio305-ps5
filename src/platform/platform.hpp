// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 ZackBeal
#pragma once
#include <cstdarg>
#include <string>
#include <utility>

#include "log.hpp"

namespace sr {

// Persistent state dir. Credentials live here (chmod 600), never audio.
#ifdef SR_PS5
inline constexpr const char* kDataDir = "/data/radio305";
#else
inline constexpr const char* kDataDir = "./.radio305";
#endif

// Legacy `logf` always emits (never level-filtered). New code should use
// `logInfo`/`logWarn`/`logErr`/`logDbg` or `SR_LOG` macros for level-aware emission.
// Declared here with the printf attribute so existing format mistakes keep being caught.
void logf(const char* fmt, ...) __attribute__((format(printf, 1, 2)));

// Level wrappers: inline forward to logfBody() after the level gate, so a
// gated-off call is one relaxed atomic load and touches no mutex or file.
template <typename... Args>
inline void logErr(const char* fmt, Args&&... args) {
  if (shouldEmit(LogLevel::Err)) logfBody(LogLevel::Err, fmt, std::forward<Args>(args)...);
}
template <typename... Args>
inline void logWarn(const char* fmt, Args&&... args) {
  if (shouldEmit(LogLevel::Warn)) logfBody(LogLevel::Warn, fmt, std::forward<Args>(args)...);
}
template <typename... Args>
inline void logInfo(const char* fmt, Args&&... args) {
  if (shouldEmit(LogLevel::Info)) logfBody(LogLevel::Info, fmt, std::forward<Args>(args)...);
}
template <typename... Args>
inline void logDbg(const char* fmt, Args&&... args) {
  if (shouldEmit(LogLevel::Debug)) logfBody(LogLevel::Debug, fmt, std::forward<Args>(args)...);
}

void notify(const std::string& msg);  // PS5 toast; stderr on host
bool ensureDir(const char* path);
bool readFile(const std::string& path, std::string& out);
bool writeFilePrivate(const std::string& path, const std::string& data);

}  // namespace sr
