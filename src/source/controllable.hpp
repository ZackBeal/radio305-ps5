// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 ZackBeal
#pragma once
#include <cstdint>

namespace sr {
// The wheel's pause hint: nothing to offer, Pause (playing), or Play (paused by the listener).
enum class PauseAction : uint8_t { None, Pause, Play };

// What the wheel's triggers drive: Soloist, the station switch, or a test source.
class Controllable {
 public:
  virtual ~Controllable() = default;
  virtual void next() {}
  virtual void previous() {}
  virtual void setPaused(bool) {}
  // The Triangle play/pause toggle: flips the pause of the tuned input only (see StationSwitch).
  virtual void togglePaused() {}
};
}  // namespace sr
