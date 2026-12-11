// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 ZackBeal
#pragma once
// The picture for a song with no cover anywhere (no embedded art, no folder picture): a soft grey
// gradient with a grey double note, drawn here (our own design, no image file), 128x128 RGBA like
// every other cover.
#include <cstdint>
#include <vector>

namespace sr {

const std::vector<uint8_t>& noArtworkPicture();
// The same style with a speaker: the Spotify input with nothing to play (not connected, nothing
// playing, Soloist offline or signed out).
const std::vector<uint8_t>& idlePicture();

}  // namespace sr
