#pragma once
// The picture for a song with no cover anywhere (no embedded art, no folder picture): a soft grey
// gradient with a grey double note, drawn here (our own design, no image file), 128x128 RGBA like
// every other cover.
#include <cstdint>
#include <vector>

namespace sr {

const std::vector<uint8_t>& noArtworkPicture();

}  // namespace sr
