// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 ZackBeal
#pragma once
// A song's own cover picture, embedded in the file: MP3 ID3v2 APIC (v2.3 / v2.4) and PIC (v2.2)
// frames, FLAC PICTURE metadata blocks. The front cover (picture type 3) wins, else the first
// picture. Only the tag / metadata area is read, never the audio; files are untrusted, so every
// size is checked and capped.
#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace sr {

inline constexpr size_t kMaxEmbeddedPicture = 8u << 20;

// The picture's encoded bytes (JPEG / PNG as stored). false = none (or unreadable).
bool readEmbeddedPicture(const std::string& path, std::vector<uint8_t>& image);

// Exposed for tests: a whole ID3v2 tag (header included), FLAC metadata from "fLaC" on.
bool id3Picture(const uint8_t* tag, size_t n, std::vector<uint8_t>& image);
bool flacPicture(const uint8_t* p, size_t n, std::vector<uint8_t>& image);

}  // namespace sr
