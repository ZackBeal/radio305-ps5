/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Copyright (C) 2026 ZackBeal */
/*
 * Sentinel values loaded into caller-saved registers by fault_sites.S and
 * expected in the signal ucontext by signal_context.c.
 *
 * Plain hex literals with no integer suffix: this header is included from
 * assembly, where an "ULL" suffix is not valid. Every value is < 2^63, so
 * the same literal is a valid signed 64-bit C constant too.
 */
#ifndef SCT_SENTINELS_H
#define SCT_SENTINELS_H

#define SCT_SENTINEL_RAX  0x5343545241585331
#define SCT_SENTINEL_RCX  0x5343545243435831
#define SCT_SENTINEL_RDX  0x5343545244584431
#define SCT_SENTINEL_RSI  0x5343545253495331
#define SCT_SENTINEL_RDI  0x5343545244494431
#define SCT_SENTINEL_R8   0x5343545238583831
#define SCT_SENTINEL_R9   0x5343545239583831
#define SCT_SENTINEL_R10  0x5343545210383031
#define SCT_SENTINEL_R11  0x5343545211313831

#endif /* SCT_SENTINELS_H */
