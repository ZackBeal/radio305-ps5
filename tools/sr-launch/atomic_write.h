// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 ZackBeal
#ifndef SR_LAUNCH_ATOMIC_WRITE_H
#define SR_LAUNCH_ATOMIC_WRITE_H

#include <stddef.h>

/* Publish `data` at `path` atomically, sr-launch's C twin of
 * src/platform/atomic_file.hpp (the launcher is freestanding C and cannot
 * call C++). Same contract: a uniquely named temp in the same directory
 * (path + ".tmp." + pid + "." + per-process sequence), created
 * O_WRONLY|O_CREAT|O_EXCL|O_NOFOLLOW with mode 0600 and retried on EEXIST (up
 * to 100 slots), then write-all, fsync, close and rename over `path`; the
 * temp is unlinked on any failure. A symlink at `path` itself is not defended
 * against: rename(2) replaces the link, so the published file is a regular
 * file at `path`.
 *
 * Returns 0 on success, -1 on failure (errno set). File mode fixed to 0600. */
int sr_launch_atomic_write(const char* path, const void* data, size_t len);

#endif
