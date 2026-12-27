// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 ZackBeal
#include "game/radio_hint.hpp"

#include <utility>

namespace sr {
namespace {

bool isAsciiSpace(char c) {
  return c == ' ' || c == '\t' || c == '\n' || c == '\r' || c == '\v' || c == '\f';
}

char asciiLower(char c) { return (c >= 'A' && c <= 'Z') ? static_cast<char>(c - 'A' + 'a') : c; }

uint8_t capBitsOf(const HintCapabilities& caps) {
  return static_cast<uint8_t>((caps.pause != PauseAction::None ? 1 : 0) | (caps.skippable ? 2 : 0) |
                              (caps.multiInput ? 4 : 0));
}

HintEntry makeEntry(HintAction action, HintTier tier, InputDevice dev, std::string label) {
  return HintEntry{action, tier, glyphFor(dev, action), std::move(label)};
}

// Expanded: every capability, in order: pause, skip, both inputs. Compact: the core pair only
// (pause left, skip middle, max 2), and the input switch alone when neither core entry exists.
std::vector<HintEntry> buildEntries(const HintCapabilities& caps, InputDevice dev, bool expanded) {
  std::vector<HintEntry> out;
  if (caps.pause != PauseAction::None) {
    out.push_back(makeEntry(HintAction::TogglePause, HintTier::P0Core, dev,
                            caps.pause == PauseAction::Play ? "Play" : "Pause"));
  }
  if (caps.skippable) out.push_back(makeEntry(HintAction::SkipTrack, HintTier::P0Core, dev, "Skip"));
  if (expanded) {
    if (caps.multiInput) out.push_back(makeEntry(HintAction::NextInput, HintTier::P1Secondary, dev, "Input"));
  } else if (out.empty() && caps.multiInput) {
    out.push_back(makeEntry(HintAction::NextInput, HintTier::P1Secondary, dev, "Input"));
  }
  return out;
}

}  // namespace

bool parseHintMode(const std::string& raw, HintMode& out) {
  size_t begin = 0, end = raw.size();
  while (begin < end && isAsciiSpace(raw[begin])) ++begin;
  while (end > begin && isAsciiSpace(raw[end - 1])) --end;
  std::string s;
  s.reserve(end - begin);
  for (size_t i = begin; i < end; ++i) s.push_back(asciiLower(raw[i]));

  if (s == "off" || s == "0" || s == "false" || s == "no") {
    out = HintMode::Off;
  } else if (s == "minimal") {
    out = HintMode::Minimal;
  } else if (s == "auto") {
    out = HintMode::Auto;
  } else if (s == "always" || s == "1" || s == "true" || s == "yes" || s == "on") {
    out = HintMode::Always;
  } else {
    return false;
  }
  return true;
}

const char* hintModeName(HintMode m) {
  switch (m) {
    case HintMode::Off: return "off";
    case HintMode::Minimal: return "minimal";
    case HintMode::Auto: return "auto";
    case HintMode::Always: return "always";
  }
  return "off";
}

HintMode clampHintMode(int v) {
  if (v < 0) v = 0;
  if (v > 3) v = 3;
  return static_cast<HintMode>(v);
}

std::string glyphFor(InputDevice dev, HintAction action) {
  switch (dev) {
    case InputDevice::PlayStation:
      switch (action) {
        case HintAction::TogglePause: return "~INPUT_SCRIPT_RUP~";
        case HintAction::SkipTrack: return "~INPUT_SCRIPT_LT~/~INPUT_SCRIPT_RT~";
        case HintAction::NextInput: return "~INPUT_SCRIPT_LT~+~INPUT_SCRIPT_RT~";
      }
      break;
    case InputDevice::Xbox:
      switch (action) {
        case HintAction::TogglePause: return "[Y]";
        case HintAction::SkipTrack: return "[LT]/[RT]";
        case HintAction::NextInput: return "[LT]+[RT]";
      }
      break;
    case InputDevice::Kbm:
      switch (action) {
        case HintAction::TogglePause: return "[P]";
        case HintAction::SkipTrack: return "[<]/[>]";
        case HintAction::NextInput: return "[Tab]";
      }
      break;
  }
  return {};
}

std::string NativeWheelHintAdapter::render(const HintViewModel& vm, const HintStyle& /*style*/) const {
  if (vm.state == HintUiState::Hidden) return {};
  if (vm.state == HintUiState::ConflictWarning && !vm.conflictBanner.empty()) return vm.conflictBanner;

  std::string out;
  uint32_t shown = 0;
  for (const HintEntry& e : vm.entries) {
    if (!e.enabled) continue;
    if (vm.maxVisible != 0 && shown >= vm.maxVisible) break;
    if (shown) out += "   ";
    if (e.glyph.empty()) {
      out += e.label;
    } else {
      out += e.glyph;
      out += ' ';
      out += e.label;
    }
    ++shown;
  }
  return out;
}

std::string NativeWheelHintAdapter::formatForNativeWheel(HintMode mode, bool expanded,
                                                         const HintCapabilities& caps, InputDevice dev,
                                                         const std::string& customMulti,
                                                         const std::string& customSingle) {
  if (mode == HintMode::Off) return {};
  if (caps.skippable) {
    const std::string& custom = caps.multiInput ? customMulti : customSingle;
    if (!custom.empty()) return custom;
  }
  const bool wide = mode == HintMode::Always || (mode == HintMode::Auto && expanded);
  HintViewModel vm;
  vm.state = wide ? HintUiState::ExpandedWheel : HintUiState::CompactPill;
  vm.device = dev;
  vm.maxVisible = wide ? 3u : 2u;
  vm.entries = buildEntries(caps, dev, wide);
  return NativeWheelHintAdapter().render(vm, HintStyle{});
}

// ---- RadioHintController ----

bool RadioHintController::update(int64_t nowMs, bool wheelOpen, bool onOurs, bool gestureActive) {
  // Dwell over the interval since the last poll, in the state that held over that interval.
  if (haveLast_ && nowMs > lastMs_ && wheelOpen_ && onOurs_ && !gestureActive_) dwellMs_ += nowMs - lastMs_;
  if (mode_ == HintMode::Auto && dwellMs_ >= kAutoCollapseDwellMs) pendingCollapse_ = true;
  haveLast_ = true;
  lastMs_ = nowMs;

  // Each session counts at most once, after settling on our station for kMinSessionOnOursMs.
  auto countOurSession = [this]() {
    sessionCountedOurs_ = true;
    ++sessionOpens_;
    if (mode_ == HintMode::Auto && sessionOpens_ >= kAutoCollapseOpens) pendingCollapse_ = true;
  };
  // Qualify before the transitions below clear the state. The state held over the interval is still
  // in place here, so a session that settled long enough counts even when this poll is its close.
  if (wheelOpen_ && onOurs_ && onOursSet_ && !sessionCountedOurs_ && nowMs >= onOursSinceMs_ &&
      nowMs - onOursSinceMs_ >= kMinSessionOnOursMs) {
    countOurSession();
  }

  if (wheelOpen && !wheelOpen_) {  // session start
    sessionCountedOurs_ = false;
    onOursSet_ = false;
  }
  if (!wheelOpen && wheelOpen_) {  // session end: the only point where Auto collapses
    if (mode_ == HintMode::Auto && pendingCollapse_) collapsed_ = true;
    pendingCollapse_ = false;
    sessionCountedOurs_ = false;
    onOursSet_ = false;
  }
  wheelOpen_ = wheelOpen;
  onOurs_ = onOurs;
  gestureActive_ = gestureActive;

  if (wheelOpen && onOurs) {
    if (!onOursSet_) {
      onOursSet_ = true;
      onOursSinceMs_ = nowMs;
    }
    if (!sessionCountedOurs_ && nowMs - onOursSinceMs_ >= kMinSessionOnOursMs) countOurSession();
  } else {
    onOursSet_ = false;
  }

  commitDevice(nowMs);
  settleCaps(nowMs);
  return refreshLine();
}

bool RadioHintController::onGesture(int64_t /*nowMs*/, TriggerGesture::Event ev) {
  switch (ev) {
    case TriggerGesture::Event::None:
      return false;
    case TriggerGesture::Event::NextChannel:
      reexpand();
      break;
    case TriggerGesture::Event::Previous:
    case TriggerGesture::Event::Next:
    case TriggerGesture::Event::TogglePause:
      if (mode_ == HintMode::Auto) {
        if (wheelOpen_) {
          pendingCollapse_ = true;  // applied when the wheel closes, never mid-open
        } else {
          collapsed_ = true;
          pendingCollapse_ = false;
        }
      }
      break;
  }
  return refreshLine();
}

bool RadioHintController::setInputId(const std::string& stableId) {
  if (stableId == inputId_) return false;
  inputId_ = stableId;
  reexpand();
  return refreshLine();
}

bool RadioHintController::setCapabilities(int64_t nowMs, const HintCapabilities& caps) {
  const uint8_t bits = capBitsOf(caps);
  caps_ = caps;
  if (!haveCaps_) {  // the first report is the baseline: no debounce, no re-expand
    haveCaps_ = true;
    curCapBits_ = bits;
    debouncedCapBits_ = bits;
    capSinceMs_ = nowMs;
  } else if (bits != curCapBits_) {
    curCapBits_ = bits;
    capSinceMs_ = nowMs;
  }
  settleCaps(nowMs);
  return refreshLine();
}

bool RadioHintController::setDevice(int64_t nowMs, InputDevice dev) {
  if (!haveDevice_) {  // the first device is immediate
    haveDevice_ = true;
    device_ = dev;
    devicePending_ = false;
    return refreshLine();
  }
  if (dev == device_) {
    devicePending_ = false;  // a bounce back cancels the switch
  } else {
    if (!devicePending_ || pendingDevice_ != dev) {
      devicePending_ = true;
      pendingDevice_ = dev;
      devicePendingSinceMs_ = nowMs;
    }
    commitDevice(nowMs);
  }
  return refreshLine();
}

bool RadioHintController::setMode(HintMode m) {
  if (m == mode_) return false;
  mode_ = m;
  reexpand();
  return refreshLine();
}

bool RadioHintController::setCustomOverride(const std::string& multi, const std::string& single) {
  if (multi == customMulti_ && single == customSingle_) return false;
  customMulti_ = multi;
  customSingle_ = single;
  ++customGen_;
  return refreshLine();
}

bool RadioHintController::setSuppressed(bool suppressed) {
  // Suppression changes uiState() only; the pre-armed wheel line does not depend on it.
  suppressed_ = suppressed;
  return false;
}

bool RadioHintController::resetSession() {
  reexpand();
  wheelOpen_ = false;
  onOurs_ = false;
  gestureActive_ = false;
  sessionCountedOurs_ = false;
  onOursSet_ = false;
  return refreshLine();
}

HintUiState RadioHintController::uiState() const {
  if (mode_ == HintMode::Off || suppressed_ || !wheelOpen_ || !onOurs_) return HintUiState::Hidden;
  if (caps_.inputConflict) return HintUiState::ConflictWarning;
  return isExpanded() ? HintUiState::ExpandedWheel : HintUiState::CompactPill;
}

bool RadioHintController::isExpanded() const {
  switch (mode_) {
    case HintMode::Always: return true;
    case HintMode::Auto: return !collapsed_;
    case HintMode::Off:
    case HintMode::Minimal: return false;
  }
  return false;
}

HintViewModel RadioHintController::buildViewModel() const {
  HintViewModel vm;
  vm.state = uiState();
  vm.device = device_;
  vm.reducedMotion = false;
  const bool expanded = isExpanded();
  vm.maxVisible = expanded ? 3u : 2u;
  if (vm.state == HintUiState::ConflictWarning) vm.conflictBanner = caps_.conflictText;
  if (vm.state != HintUiState::Hidden) vm.entries = buildEntries(caps_, device_, expanded);
  return vm;
}

bool RadioHintController::refreshLine() {
  // Steady state: the inputs that shape the line are unchanged, so nothing is formatted.
  const LineKey key{mode_, isExpanded(), caps_.skippable, caps_.multiInput, caps_.pause, device_, customGen_};
  if (haveKey_ && key == lastKey_) return false;
  haveKey_ = true;
  lastKey_ = key;
  std::string next = NativeWheelHintAdapter::formatForNativeWheel(mode_, key.expanded, caps_, device_,
                                                                  customMulti_, customSingle_);
  if (next == rendered_) return false;
  rendered_ = std::move(next);
  return true;
}

void RadioHintController::commitDevice(int64_t nowMs) {
  if (devicePending_ && nowMs - devicePendingSinceMs_ >= kDeviceSwitchDebounceMs) {
    device_ = pendingDevice_;
    devicePending_ = false;
  }
}

void RadioHintController::settleCaps(int64_t nowMs) {
  if (!haveCaps_ || curCapBits_ == debouncedCapBits_) return;
  if (nowMs - capSinceMs_ < kCapDebounceMs) return;
  // A change commits once it has held for kCapDebounceMs, so a flap shorter than that never shows.
  // A gain re-expands, also while compact; a sustained loss commits too, without re-expanding.
  const uint8_t prev = debouncedCapBits_;
  debouncedCapBits_ = curCapBits_;
  if ((curCapBits_ & static_cast<uint8_t>(~prev)) != 0) reexpand();
}

void RadioHintController::reexpand() {
  collapsed_ = false;
  pendingCollapse_ = false;
  sessionOpens_ = 0;
  dwellMs_ = 0;
}

}  // namespace sr
