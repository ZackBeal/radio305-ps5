// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 ZackBeal
#pragma once

#include <cstddef>
#include <string>

namespace sr::atomic_file {

// Publish `data` at `path` atomically: a uniquely named temp in the same
// directory (path + ".tmp." + pid + "." + per-process sequence), created
// O_WRONLY|O_CREAT|O_EXCL|O_NOFOLLOW with mode 0600 and retried on EEXIST
// (up to 100 slots), then write-all, fsync, close and rename over `path`.
// Readers therefore see the complete old file or the complete new one, never
// a partial write; a stale symlink/hardlink at a predictable temp name is
// neither followed nor truncated, and concurrent writers cannot clobber each
// other's temp. The temp is unlinked on any failure.
//
// The temp is 0600 (our atomic writes are private). A symlink at `path`
// itself is not defended against: rename(2) replaces the link, not its
// target, so the published file is a regular file at `path`.
//
// Returns true on success. On failure, if `err != nullptr`, *err is set to a
// short human-readable description (POSIX strerror, no path interpolation)
// and the original errno value is left in `errno`.
bool write(const std::string& path, const std::string& data, std::string* err = nullptr);
bool write(const std::string& path, const void* data, size_t len, std::string* err = nullptr);

}  // namespace sr::atomic_file
