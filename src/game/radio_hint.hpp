// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 ZackBeal
#pragma once
// Radio hints: the control hint shown on the radio wheel for our station, and how it adapts
// (progressive disclosure in Auto mode: expanded at first, compact once the listener knows the
// controls). Platform-neutral: no game memory, no OS calls. The game side pushes the inputs in
// (wheel open, our station tuned, input identity, capabilities, device, gestures) and reads
// wheelLine(), which changes only when the rendered text changes.
#include <cstdint>
#include <string>
#include <vector>

#include "game/trigger_gesture.hpp"
#include "source/controllable.hpp"

namespace sr {

// Off: no hint. Minimal: compact always. Auto: expanded until the listener has settled on our
// station enough (see RadioHintController). Always: expanded always.
enum class HintMode : int { Off = 0, Minimal = 1, Auto = 2, Always = 3 };

// Accepts "off"|"0"|"false"|"no", "minimal", "auto", "always"|"1"|"true"|"yes"|"on" (ASCII
// whitespace trimmed, case-insensitive). Anything else returns false and leaves `out` unchanged.
bool parseHintMode(const std::string& raw, HintMode& out);
// "off", "minimal", "auto", "always".
const char* hintModeName(HintMode m);
// Clamps to 0..3.
HintMode clampHintMode(int v);

enum class HintUiState { Hidden, Ambient, CompactPill, ExpandedWheel, ConflictWarning };
// P0 is always shown when it applies; P1 is secondary (shown when expanded or as a fallback);
// P2 is contextual (reserved, not produced by the controller yet).
enum class HintTier { P0Core = 0, P1Secondary = 1, P2Contextual = 2 };
enum class InputDevice { PlayStation, Xbox, Kbm };
enum class HintAction { TogglePause, SkipTrack, NextInput };

// The keycap text for an action on a device (PlayStation uses the game's own script glyphs).
std::string glyphFor(InputDevice dev, HintAction action);

struct HintCapabilities {
  bool skippable = false;
  PauseAction pause = PauseAction::None;
  bool multiInput = false;   // more than one input: L2+R2 switches
  bool inputConflict = false;
  std::string conflictText;  // shown instead of the hints when inputConflict
};

// Accepted by the renderers for a future HUD. NativeWheelHintAdapter ignores it.
struct HintStyle {
  float scale = 1.0f;
  float safeZoneX = 0.0f;
  float safeZoneY = 0.0f;
  bool reducedMotion = false;
};

struct HintEntry {
  HintAction action;
  HintTier tier;
  std::string glyph;
  std::string label;
  bool enabled = true;
};

struct HintViewModel {
  HintUiState state = HintUiState::Hidden;
  InputDevice device = InputDevice::PlayStation;
  std::vector<HintEntry> entries;
  std::string conflictBanner;
  uint32_t maxVisible = 0;  // 0 = no cap; the adapter emits at most this many enabled entries
  bool reducedMotion = false;
};

class IHintRenderer {
 public:
  virtual ~IHintRenderer() = default;
  virtual std::string render(const HintViewModel& vm, const HintStyle& style) const = 0;
};

// Renders a view model into the GTA VI native wheel text (the wheel's own text object, one line).
// The native wheel has no HUD overlay API, so HintStyle is ignored.
class NativeWheelHintAdapter final : public IHintRenderer {
 public:
  std::string render(const HintViewModel& vm, const HintStyle& style) const override;

  // The wheel line for a mode, the expanded/compact choice and the capabilities. Mode Always is
  // always expanded and Minimal always compact; `expanded` only decides in Auto. A custom
  // override (multi or single, by multiInput) replaces the line when the input is skippable.
  static std::string formatForNativeWheel(HintMode mode, bool expanded, const HintCapabilities& caps,
                                          InputDevice dev, const std::string& customMulti,
                                          const std::string& customSingle);
};

class RadioHintController {
 public:
  static constexpr int64_t kMinSessionOnOursMs = 400;     // on our station this long counts as one open
  static constexpr int64_t kAutoCollapseDwellMs = 6000;   // cumulative open dwell (not while a gesture is active)
  static constexpr int kAutoCollapseOpens = 3;            // wheel sessions on our station before collapsing
  static constexpr int64_t kCapDebounceMs = 1000;         // capability change must hold this long
  static constexpr int64_t kDeviceSwitchDebounceMs = 150;

  // Every mutator returns true when wheelLine() changed. Times are milliseconds on one clock.

  // Feeds the wheel state; call on every poll. Dwell and the session counts use the state held
  // over the interval since the previous call. Also settles device and capability debounces.
  bool update(int64_t nowMs, bool wheelOpen, bool onOurs, bool gestureActive);
  bool onGesture(int64_t nowMs, TriggerGesture::Event ev);
  // Stable identity of the tuned input. Calling with the same id again is a no-op.
  bool setInputId(const std::string& stableId);
  bool setCapabilities(int64_t nowMs, const HintCapabilities& caps);
  bool setDevice(int64_t nowMs, InputDevice dev);
  bool setMode(HintMode m);
  bool setCustomOverride(const std::string& multi, const std::string& single);
  // Pause menu or cutscene: uiState() is Hidden; wheelLine() stays ready.
  bool setSuppressed(bool suppressed);
  // Game re-attach: forget the Auto learning and the wheel state.
  bool resetSession();

  HintMode mode() const { return mode_; }
  HintUiState uiState() const;
  InputDevice device() const { return device_; }
  bool isExpanded() const;
  HintViewModel buildViewModel() const;
  // The cached native wheel line, pre-armed for the next wheel open.
  const std::string& wheelLine() const { return rendered_; }

 private:
  bool refreshLine();
  void commitDevice(int64_t nowMs);
  void settleCaps(int64_t nowMs);
  void reexpand();

  HintMode mode_ = HintMode::Auto;
  InputDevice device_ = InputDevice::PlayStation;
  bool haveDevice_ = false;
  bool devicePending_ = false;
  InputDevice pendingDevice_ = InputDevice::PlayStation;
  int64_t devicePendingSinceMs_ = 0;

  HintCapabilities caps_;
  bool haveCaps_ = false;
  uint8_t curCapBits_ = 0;
  uint8_t debouncedCapBits_ = 0;
  int64_t capSinceMs_ = 0;  // when curCapBits_ last changed

  std::string inputId_;
  bool suppressed_ = false;
  std::string customMulti_, customSingle_;
  uint32_t customGen_ = 0;

  bool collapsed_ = false;
  bool pendingCollapse_ = false;
  int sessionOpens_ = 0;
  int64_t dwellMs_ = 0;
  bool wheelOpen_ = false, onOurs_ = false, gestureActive_ = false;
  bool sessionCountedOurs_ = false;
  bool onOursSet_ = false;
  int64_t onOursSinceMs_ = 0;
  bool haveLast_ = false;
  int64_t lastMs_ = 0;

  struct LineKey {
    HintMode mode;
    bool expanded;
    bool skippable;
    bool multi;
    PauseAction pause;
    InputDevice dev;
    uint32_t customGen;
    bool operator==(const LineKey& o) const {
      return mode == o.mode && expanded == o.expanded && skippable == o.skippable && multi == o.multi &&
             pause == o.pause && dev == o.dev && customGen == o.customGen;
    }
  };
  LineKey lastKey_{HintMode::Auto, false, false, false, PauseAction::None, InputDevice::PlayStation, 0};
  bool haveKey_ = false;
  std::string rendered_;
};

}  // namespace sr
