// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 ZackBeal
// RadioHint: mode parsing and names, PlayStation/Xbox/KBM glyphs, the expanded and compact wheel lines,
// custom overrides, Auto progressive disclosure on a fake clock (sessions, dwell, gestures, stable input
// id, capability debounce, device debounce, session reset), suppression, conflict, changed-only mutators.
#include <cstdio>
#include <string>

#include "game/radio_hint.hpp"

using namespace sr;
using E = TriggerGesture::Event;
static int g_fail = 0;
#define CHECK(c) \
  do { if (!(c)) { std::fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); ++g_fail; } } while (0)

static void expectLine(const std::string& got, const char* want, const char* what) {
  if (got != want) {
    std::fprintf(stderr, "FAIL %s: got [%s] want [%s]\n", what, got.c_str(), want);
    ++g_fail;
  }
}

static HintCapabilities caps(bool skip, PauseAction p, bool multi) {
  HintCapabilities c;
  c.skippable = skip;
  c.pause = p;
  c.multiInput = multi;
  return c;
}

// Polls the controller every 100 ms for `ms` with the wheel state held (the sink's poll).
static void run(RadioHintController& c, int64_t& t, int64_t ms, bool open, bool ours, bool gesture = false) {
  for (int64_t end = t + ms; t < end; t += 100) c.update(t, open, ours, gesture);
}

// One wheel session held on our station for onMs, then closed.
static void session(RadioHintController& c, int64_t& t, int64_t onMs = 500) {
  run(c, t, onMs, true, true);
  c.update(t, false, false, false);
  t += 100;
}

// Three counted sessions: Auto collapses at the third close.
static void collapse(RadioHintController& c, int64_t& t) {
  session(c, t);
  session(c, t);
  session(c, t);
}

static void setupStation(RadioHintController& c, int64_t t) {
  c.setDevice(t, InputDevice::PlayStation);
  c.setInputId("station-a");
  c.setCapabilities(t, caps(true, PauseAction::Pause, true));
}

static void testParseAndNames() {
  const char* offs[] = {"off", "OFF", " Off\t", "0", "false", "FALSE", "no", "\n no \r"};
  for (const char* s : offs) {
    HintMode m = HintMode::Always;
    CHECK(parseHintMode(s, m));
    CHECK(m == HintMode::Off);
  }
  HintMode m = HintMode::Off;
  CHECK(parseHintMode("minimal", m) && m == HintMode::Minimal);
  CHECK(parseHintMode("  MINIMAL  ", m) && m == HintMode::Minimal);
  CHECK(parseHintMode("auto", m) && m == HintMode::Auto);
  CHECK(parseHintMode("Auto", m) && m == HintMode::Auto);
  const char* alwaysVals[] = {"always", "1", "true", "yes", "on", " ON ", "Always"};
  for (const char* s : alwaysVals) {
    m = HintMode::Off;
    CHECK(parseHintMode(s, m));
    CHECK(m == HintMode::Always);
  }
  // Invalid input is rejected and leaves the output alone.
  const char* bad[] = {"", "   ", "maybe", "2", "-1", "offf", "on off", "minimal!", "a uto"};
  for (const char* s : bad) {
    HintMode out = HintMode::Auto;
    CHECK(!parseHintMode(s, out));
    CHECK(out == HintMode::Auto);
  }

  CHECK(std::string(hintModeName(HintMode::Off)) == "off");
  CHECK(std::string(hintModeName(HintMode::Minimal)) == "minimal");
  CHECK(std::string(hintModeName(HintMode::Auto)) == "auto");
  CHECK(std::string(hintModeName(HintMode::Always)) == "always");

  CHECK(clampHintMode(-5) == HintMode::Off);
  CHECK(clampHintMode(0) == HintMode::Off);
  CHECK(clampHintMode(1) == HintMode::Minimal);
  CHECK(clampHintMode(2) == HintMode::Auto);
  CHECK(clampHintMode(3) == HintMode::Always);
  CHECK(clampHintMode(9) == HintMode::Always);
}

static void testGlyphs() {
  expectLine(glyphFor(InputDevice::PlayStation, HintAction::TogglePause), "~INPUT_SCRIPT_RUP~", "ps toggle");
  expectLine(glyphFor(InputDevice::PlayStation, HintAction::SkipTrack), "~INPUT_SCRIPT_LT~/~INPUT_SCRIPT_RT~", "ps skip");
  expectLine(glyphFor(InputDevice::PlayStation, HintAction::NextInput), "~INPUT_SCRIPT_LT~+~INPUT_SCRIPT_RT~", "ps next");
  expectLine(glyphFor(InputDevice::Xbox, HintAction::TogglePause), "[Y]", "xbox toggle");
  expectLine(glyphFor(InputDevice::Xbox, HintAction::SkipTrack), "[LT]/[RT]", "xbox skip");
  expectLine(glyphFor(InputDevice::Xbox, HintAction::NextInput), "[LT]+[RT]", "xbox next");
  expectLine(glyphFor(InputDevice::Kbm, HintAction::TogglePause), "[P]", "kbm toggle");
  expectLine(glyphFor(InputDevice::Kbm, HintAction::SkipTrack), "[<]/[>]", "kbm skip");
  expectLine(glyphFor(InputDevice::Kbm, HintAction::NextInput), "[Tab]", "kbm next");
}

struct Row {
  bool skip;
  PauseAction pause;
  bool multi;
  const char* expect;
};

// All 12 expanded PlayStation lines (Always, or Auto before collapse).
static const Row kExpanded[] = {
    {true, PauseAction::Pause, true, "~INPUT_SCRIPT_RUP~ Pause   ~INPUT_SCRIPT_LT~/~INPUT_SCRIPT_RT~ Skip   ~INPUT_SCRIPT_LT~+~INPUT_SCRIPT_RT~ Input"},
    {true, PauseAction::Play, true, "~INPUT_SCRIPT_RUP~ Play   ~INPUT_SCRIPT_LT~/~INPUT_SCRIPT_RT~ Skip   ~INPUT_SCRIPT_LT~+~INPUT_SCRIPT_RT~ Input"},
    {true, PauseAction::Pause, false, "~INPUT_SCRIPT_RUP~ Pause   ~INPUT_SCRIPT_LT~/~INPUT_SCRIPT_RT~ Skip"},
    {true, PauseAction::Play, false, "~INPUT_SCRIPT_RUP~ Play   ~INPUT_SCRIPT_LT~/~INPUT_SCRIPT_RT~ Skip"},
    {true, PauseAction::None, true, "~INPUT_SCRIPT_LT~/~INPUT_SCRIPT_RT~ Skip   ~INPUT_SCRIPT_LT~+~INPUT_SCRIPT_RT~ Input"},
    {true, PauseAction::None, false, "~INPUT_SCRIPT_LT~/~INPUT_SCRIPT_RT~ Skip"},
    {false, PauseAction::Pause, true, "~INPUT_SCRIPT_RUP~ Pause   ~INPUT_SCRIPT_LT~+~INPUT_SCRIPT_RT~ Input"},
    {false, PauseAction::Play, true, "~INPUT_SCRIPT_RUP~ Play   ~INPUT_SCRIPT_LT~+~INPUT_SCRIPT_RT~ Input"},
    {false, PauseAction::Pause, false, "~INPUT_SCRIPT_RUP~ Pause"},
    {false, PauseAction::Play, false, "~INPUT_SCRIPT_RUP~ Play"},
    {false, PauseAction::None, true, "~INPUT_SCRIPT_LT~+~INPUT_SCRIPT_RT~ Input"},
    {false, PauseAction::None, false, ""},
};

// The compact PlayStation lines (Minimal, or Auto after collapse).
static const Row kCompact[] = {
    {true, PauseAction::Pause, true, "~INPUT_SCRIPT_RUP~ Pause   ~INPUT_SCRIPT_LT~/~INPUT_SCRIPT_RT~ Skip"},
    {true, PauseAction::Play, true, "~INPUT_SCRIPT_RUP~ Play   ~INPUT_SCRIPT_LT~/~INPUT_SCRIPT_RT~ Skip"},
    {true, PauseAction::None, true, "~INPUT_SCRIPT_LT~/~INPUT_SCRIPT_RT~ Skip"},
    {true, PauseAction::Pause, false, "~INPUT_SCRIPT_RUP~ Pause   ~INPUT_SCRIPT_LT~/~INPUT_SCRIPT_RT~ Skip"},
    {false, PauseAction::Pause, true, "~INPUT_SCRIPT_RUP~ Pause"},
    {false, PauseAction::Play, true, "~INPUT_SCRIPT_RUP~ Play"},
    {false, PauseAction::None, true, "~INPUT_SCRIPT_LT~+~INPUT_SCRIPT_RT~ Input"},
    {false, PauseAction::None, false, ""},
};

static void testWheelLines() {
  for (const Row& r : kExpanded) {
    expectLine(NativeWheelHintAdapter::formatForNativeWheel(HintMode::Always, true, caps(r.skip, r.pause, r.multi),
                                                            InputDevice::PlayStation, "", ""),
               r.expect, "expanded (Always)");
    expectLine(NativeWheelHintAdapter::formatForNativeWheel(HintMode::Auto, true, caps(r.skip, r.pause, r.multi),
                                                            InputDevice::PlayStation, "", ""),
               r.expect, "expanded (Auto before collapse)");
  }
  for (const Row& r : kCompact) {
    expectLine(NativeWheelHintAdapter::formatForNativeWheel(HintMode::Minimal, false, caps(r.skip, r.pause, r.multi),
                                                            InputDevice::PlayStation, "", ""),
               r.expect, "compact (Minimal)");
    expectLine(NativeWheelHintAdapter::formatForNativeWheel(HintMode::Auto, false, caps(r.skip, r.pause, r.multi),
                                                            InputDevice::PlayStation, "", ""),
               r.expect, "compact (Auto after collapse)");
  }
  // Minimal stays compact even when handed expanded=true; Always stays expanded.
  expectLine(NativeWheelHintAdapter::formatForNativeWheel(HintMode::Minimal, true, caps(true, PauseAction::Pause, true),
                                                          InputDevice::PlayStation, "", ""),
             "~INPUT_SCRIPT_RUP~ Pause   ~INPUT_SCRIPT_LT~/~INPUT_SCRIPT_RT~ Skip", "minimal ignores expanded");
  // Off renders nothing.
  expectLine(NativeWheelHintAdapter::formatForNativeWheel(HintMode::Off, true, caps(true, PauseAction::Pause, true),
                                                          InputDevice::PlayStation, "", ""),
             "", "off");
  // Xbox and KBM use their own keycaps; Input always carries its own glyph.
  expectLine(NativeWheelHintAdapter::formatForNativeWheel(HintMode::Always, true, caps(true, PauseAction::Pause, true),
                                                          InputDevice::Xbox, "", ""),
             "[Y] Pause   [LT]/[RT] Skip   [LT]+[RT] Input", "xbox expanded");
  expectLine(NativeWheelHintAdapter::formatForNativeWheel(HintMode::Always, true, caps(true, PauseAction::Pause, true),
                                                          InputDevice::Kbm, "", ""),
             "[P] Pause   [<]/[>] Skip   [Tab] Input", "kbm expanded");
  expectLine(NativeWheelHintAdapter::formatForNativeWheel(HintMode::Always, true, caps(false, PauseAction::None, true),
                                                          InputDevice::Kbm, "", ""),
             "[Tab] Input", "kbm input only");
  expectLine(NativeWheelHintAdapter::formatForNativeWheel(HintMode::Minimal, false, caps(false, PauseAction::None, true),
                                                          InputDevice::Xbox, "", ""),
             "[LT]+[RT] Input", "xbox compact P1 fallback");
  expectLine(NativeWheelHintAdapter::formatForNativeWheel(HintMode::Minimal, false, caps(true, PauseAction::None, false),
                                                          InputDevice::Kbm, "", ""),
             "[<]/[>] Skip", "kbm compact skip");

  // Compact view model: the P1 fallback is the only entry when neither core entry applies.
  RadioHintController c;
  c.setMode(HintMode::Minimal);
  c.setCapabilities(1000, caps(false, PauseAction::None, true));
  HintViewModel vm = c.buildViewModel();
  CHECK(vm.entries.size() == 0);  // hidden: nothing to show until on our station
  c.update(1000, true, true, false);
  vm = c.buildViewModel();
  CHECK(vm.state == HintUiState::CompactPill);
  CHECK(vm.entries.size() == 1);
  if (vm.entries.size() == 1) {
    CHECK(vm.entries[0].action == HintAction::NextInput);
    CHECK(vm.entries[0].tier == HintTier::P1Secondary);
  }
}

static void testAdapterDirect() {
  NativeWheelHintAdapter a;
  HintViewModel vm;
  vm.state = HintUiState::Hidden;
  vm.entries.push_back(HintEntry{HintAction::SkipTrack, HintTier::P0Core, "[S]", "Skip"});
  CHECK(a.render(vm, HintStyle{}).empty());  // Hidden: nothing

  vm.state = HintUiState::ExpandedWheel;
  vm.entries.clear();
  CHECK(a.render(vm, HintStyle{}).empty());  // no entries, no banner

  // Disabled entries are skipped; NextInput alone keeps its keycaps.
  vm.entries = {HintEntry{HintAction::TogglePause, HintTier::P0Core, "[Y]", "Pause"},
                HintEntry{HintAction::SkipTrack, HintTier::P0Core, "[S]", "Skip", false},
                HintEntry{HintAction::NextInput, HintTier::P1Secondary, "[LT]+[RT]", "Input"}};
  expectLine(a.render(vm, HintStyle{}), "[Y] Pause   [LT]+[RT] Input", "disabled skip, next input alone");

  // HintStyle does not change the native wheel text.
  HintStyle big;
  big.scale = 2.0f;
  big.safeZoneX = 0.1f;
  big.reducedMotion = true;
  expectLine(a.render(vm, big), "[Y] Pause   [LT]+[RT] Input", "style ignored");

  // Conflict: the banner replaces the entries.
  vm.state = HintUiState::ConflictWarning;
  vm.conflictBanner = "Input conflict";
  expectLine(a.render(vm, HintStyle{}), "Input conflict", "conflict banner");
  vm.conflictBanner.clear();
  expectLine(a.render(vm, HintStyle{}), "[Y] Pause   [LT]+[RT] Input", "conflict without banner shows entries");
}

static void testCustomOverrides() {
  const PauseAction p = PauseAction::Pause;
  // Applies for every mode but Off, when the input is skippable (multi or single by multiInput).
  for (HintMode m : {HintMode::Minimal, HintMode::Auto, HintMode::Always}) {
    expectLine(NativeWheelHintAdapter::formatForNativeWheel(m, true, caps(true, p, true), InputDevice::PlayStation,
                                                            "MULTI", "SINGLE"),
               "MULTI", "custom multi");
    expectLine(NativeWheelHintAdapter::formatForNativeWheel(m, false, caps(true, p, false), InputDevice::PlayStation,
                                                            "MULTI", "SINGLE"),
               "SINGLE", "custom single");
    // Not skippable: the standard line, never the override. Minimal and Auto (expanded=false)
    // emit the compact pause line; Always is always expanded.
    expectLine(NativeWheelHintAdapter::formatForNativeWheel(m, false, caps(false, p, true), InputDevice::PlayStation,
                                                            "MULTI", "SINGLE"),
               m == HintMode::Always ? "~INPUT_SCRIPT_RUP~ Pause   ~INPUT_SCRIPT_LT~+~INPUT_SCRIPT_RT~ Input"
                                     : "~INPUT_SCRIPT_RUP~ Pause",
               m == HintMode::Always ? "not skippable ignores the override (always expanded)"
                                     : "not skippable ignores the override");
  }
  expectLine(NativeWheelHintAdapter::formatForNativeWheel(HintMode::Always, true, caps(false, p, true),
                                                          InputDevice::PlayStation, "MULTI", "SINGLE"),
             "~INPUT_SCRIPT_RUP~ Pause   ~INPUT_SCRIPT_LT~+~INPUT_SCRIPT_RT~ Input", "not skippable, expanded");
  // Off ignores the override.
  expectLine(NativeWheelHintAdapter::formatForNativeWheel(HintMode::Off, true, caps(true, p, true),
                                                          InputDevice::PlayStation, "MULTI", "SINGLE"),
             "", "off ignores override");
  // An empty override falls back to the standard line.
  expectLine(NativeWheelHintAdapter::formatForNativeWheel(HintMode::Always, true, caps(true, p, true),
                                                          InputDevice::PlayStation, "", ""),
             "~INPUT_SCRIPT_RUP~ Pause   ~INPUT_SCRIPT_LT~/~INPUT_SCRIPT_RT~ Skip   ~INPUT_SCRIPT_LT~+~INPUT_SCRIPT_RT~ Input", "empty override");

  // Through the controller: an override changes the line, an identical one does not; Off ignores it.
  RadioHintController c;
  c.setMode(HintMode::Always);
  c.setInputId("a");
  c.setCapabilities(1000, caps(true, p, true));
  CHECK(c.setCustomOverride("Custom multi", "Custom single"));
  expectLine(c.wheelLine(), "Custom multi", "controller override");
  CHECK(!c.setCustomOverride("Custom multi", "Custom single"));
  c.setMode(HintMode::Off);
  CHECK(c.wheelLine().empty());
  CHECK(!c.setCustomOverride("X", "Y"));
  CHECK(c.wheelLine().empty());
}

static void testAutoDisclosure() {
  // Starts expanded.
  {
    RadioHintController c;
    int64_t t = 1000;
    setupStation(c, t);
    CHECK(c.mode() == HintMode::Auto);
    run(c, t, 300, true, true);
    CHECK(c.uiState() == HintUiState::ExpandedWheel);
    CHECK(c.isExpanded());
  }
  // Scrolling past our station three times (each < 400 ms) in one session counts 0 opens.
  {
    RadioHintController c;
    int64_t t = 1000;
    setupStation(c, t);
    run(c, t, 200, true, true);
    run(c, t, 100, true, false);
    run(c, t, 200, true, true);
    run(c, t, 100, true, false);
    run(c, t, 200, true, true);
    run(c, t, 100, true, false);
    c.update(t, false, false, false);
    t += 100;
    session(c, t);  // opens 1
    CHECK(c.isExpanded());
    session(c, t);  // opens 2
    CHECK(c.isExpanded());
    session(c, t);  // opens 3: collapses at this close
    CHECK(!c.isExpanded());
  }
  // Settling on our station several times in ONE session counts at most one open.
  {
    RadioHintController c;
    int64_t t = 1000;
    setupStation(c, t);
    run(c, t, 500, true, true);
    run(c, t, 100, true, false);
    run(c, t, 500, true, true);
    run(c, t, 100, true, false);
    run(c, t, 500, true, true);
    c.update(t, false, false, false);
    t += 100;
    CHECK(c.isExpanded());  // one open so far
    session(c, t);          // two
    CHECK(c.isExpanded());
    session(c, t);          // three: collapses
    CHECK(!c.isExpanded());
  }
  // Three separate sessions: collapses on the third close, never mid-open; the fourth open is compact.
  {
    RadioHintController c;
    int64_t t = 1000;
    setupStation(c, t);
    session(c, t);
    session(c, t);
    run(c, t, 500, true, true);
    CHECK(c.uiState() == HintUiState::ExpandedWheel);
    expectLine(c.wheelLine(), "~INPUT_SCRIPT_RUP~ Pause   ~INPUT_SCRIPT_LT~/~INPUT_SCRIPT_RT~ Skip   ~INPUT_SCRIPT_LT~+~INPUT_SCRIPT_RT~ Input",
               "expanded while open");
    const bool changed = c.update(t, false, false, false);
    t += 100;
    CHECK(changed);  // the close changes the line
    CHECK(!c.isExpanded());
    expectLine(c.wheelLine(), "~INPUT_SCRIPT_RUP~ Pause   ~INPUT_SCRIPT_LT~/~INPUT_SCRIPT_RT~ Skip",
               "pre-armed compact");
    run(c, t, 300, true, true);
    CHECK(c.uiState() == HintUiState::CompactPill);
  }
  // Dwell >= 6 s while open does not shrink mid-open; it collapses at the close.
  {
    RadioHintController c;
    int64_t t = 1000;
    setupStation(c, t);
    run(c, t, 6100, true, true);
    CHECK(c.uiState() == HintUiState::ExpandedWheel);
    c.update(t, false, false, false);
    t += 100;
    CHECK(!c.isExpanded());
  }
  // Dwell pauses while a gesture is active: 4 s gesture + 4 s idle is under 6 s of dwell.
  {
    RadioHintController c;
    int64_t t = 1000;
    setupStation(c, t);
    run(c, t, 4000, true, true, true);
    run(c, t, 4000, true, true, false);
    c.update(t, false, false, false);
    t += 100;
    CHECK(c.isExpanded());
  }
  {  // control: the same 8 s without a gesture collapses
    RadioHintController c;
    int64_t t = 1000;
    setupStation(c, t);
    run(c, t, 8000, true, true, false);
    c.update(t, false, false, false);
    t += 100;
    CHECK(!c.isExpanded());
  }
  // TogglePause + Pause->Play flip with the same input id: no re-expand; collapses at the close.
  {
    RadioHintController c;
    int64_t t = 1000;
    setupStation(c, t);
    run(c, t, 300, true, true);
    c.onGesture(t, E::TogglePause);
    c.setCapabilities(t, caps(true, PauseAction::Play, true));
    run(c, t, 1500, true, true);
    CHECK(c.uiState() == HintUiState::ExpandedWheel);
    c.update(t, false, false, false);
    t += 100;
    CHECK(!c.isExpanded());
    run(c, t, 200, true, true);
    CHECK(c.uiState() == HintUiState::CompactPill);
    expectLine(c.wheelLine(), "~INPUT_SCRIPT_RUP~ Play   ~INPUT_SCRIPT_LT~/~INPUT_SCRIPT_RT~ Skip", "compact Play");
  }
  // NextChannel re-expands immediately.
  {
    RadioHintController c;
    int64_t t = 1000;
    setupStation(c, t);
    collapse(c, t);
    CHECK(!c.isExpanded());
    run(c, t, 200, true, true);
    CHECK(c.uiState() == HintUiState::CompactPill);
    CHECK(c.onGesture(t, E::NextChannel));
    CHECK(c.uiState() == HintUiState::ExpandedWheel);
    expectLine(c.wheelLine(), "~INPUT_SCRIPT_RUP~ Pause   ~INPUT_SCRIPT_LT~/~INPUT_SCRIPT_RT~ Skip   ~INPUT_SCRIPT_LT~+~INPUT_SCRIPT_RT~ Input",
               "re-expanded line");
  }
  // A gesture while the wheel is closed collapses at once.
  {
    RadioHintController c;
    int64_t t = 1000;
    setupStation(c, t);
    CHECK(c.isExpanded());
    c.onGesture(t, E::Next);
    CHECK(!c.isExpanded());
  }
  // Stable input id: same id is a no-op; a different id re-expands at once.
  {
    RadioHintController c;
    int64_t t = 1000;
    setupStation(c, t);
    collapse(c, t);
    CHECK(!c.isExpanded());
    CHECK(!c.setInputId("station-a"));
    CHECK(!c.isExpanded());
    CHECK(c.setInputId("station-b"));
    CHECK(c.isExpanded());
  }
  // Capability flap under 1 s does not re-expand; a sustained new capability (> 1 s) does.
  {
    RadioHintController c;
    int64_t t = 1000;
    c.setDevice(t, InputDevice::PlayStation);
    c.setInputId("station-a");
    c.setCapabilities(t, caps(false, PauseAction::Pause, true));  // no skip yet
    collapse(c, t);
    CHECK(!c.isExpanded());

    run(c, t, 200, true, true);
    c.setCapabilities(t, caps(true, PauseAction::Pause, true));  // skip appears...
    run(c, t, 500, true, true);
    c.setCapabilities(t, caps(false, PauseAction::Pause, true));  // ...and goes again: a flap
    run(c, t, 1500, true, true);
    CHECK(!c.isExpanded());
    c.update(t, false, false, false);
    t += 100;
    CHECK(!c.isExpanded());

    run(c, t, 200, true, true);
    c.setCapabilities(t, caps(true, PauseAction::Pause, true));  // sustained
    run(c, t, 800, true, true);
    CHECK(!c.isExpanded());  // 700 ms: not yet
    run(c, t, 300, true, true);
    CHECK(c.uiState() == HintUiState::ExpandedWheel);  // 1000 ms: re-expands
    CHECK(c.isExpanded());
  }
  // A capability loss while expanded commits without re-expanding (collapsed: testCapLossWhileCollapsed).
  {
    RadioHintController c;
    int64_t t = 1000;
    setupStation(c, t);
    run(c, t, 200, true, true);
    c.setCapabilities(t, caps(false, PauseAction::Pause, true));  // expanded: loss commits
    run(c, t, 1200, true, true);
    CHECK(c.isExpanded());
    c.update(t, false, false, false);
    t += 100;
    CHECK(c.isExpanded());
  }
  // Mode changes reset the Auto state; Always never collapses; Minimal is always compact.
  {
    RadioHintController c;
    int64_t t = 1000;
    setupStation(c, t);
    collapse(c, t);
    CHECK(!c.isExpanded());
    c.setMode(HintMode::Minimal);  // same compact text as the collapsed Auto line: no change
    CHECK(!c.isExpanded());
    CHECK(c.setMode(HintMode::Auto));  // back to Auto: the reset re-expands
    CHECK(c.isExpanded());
  }
  {
    RadioHintController c;
    int64_t t = 1000;
    setupStation(c, t);
    c.setMode(HintMode::Always);
    collapse(c, t);
    CHECK(c.isExpanded());
    run(c, t, 200, true, true);
    CHECK(c.uiState() == HintUiState::ExpandedWheel);
  }
  {
    RadioHintController c;
    int64_t t = 1000;
    setupStation(c, t);
    c.setMode(HintMode::Minimal);
    run(c, t, 200, true, true);
    CHECK(c.uiState() == HintUiState::CompactPill);
    CHECK(!c.isExpanded());
    HintViewModel vm = c.buildViewModel();
    CHECK(vm.entries.size() == 2);
    if (vm.entries.size() == 2) {
      CHECK(vm.entries[0].action == HintAction::TogglePause && vm.entries[0].tier == HintTier::P0Core);
      CHECK(vm.entries[1].action == HintAction::SkipTrack && vm.entries[1].tier == HintTier::P0Core);
    }
    expectLine(c.wheelLine(), "~INPUT_SCRIPT_RUP~ Pause   ~INPUT_SCRIPT_LT~/~INPUT_SCRIPT_RT~ Skip", "minimal line");
  }
  // resetSession re-expands on re-attach.
  {
    RadioHintController c;
    int64_t t = 1000;
    setupStation(c, t);
    collapse(c, t);
    CHECK(!c.isExpanded());
    c.resetSession();
    CHECK(c.isExpanded());
    run(c, t, 200, true, true);
    CHECK(c.uiState() == HintUiState::ExpandedWheel);
  }
}

static void testUiStates() {
  // Hidden off our station, closed, off, and suppressed.
  {
    RadioHintController c;
    int64_t t = 1000;
    setupStation(c, t);
    run(c, t, 200, true, false);
    CHECK(c.uiState() == HintUiState::Hidden);
    run(c, t, 200, false, true);
    CHECK(c.uiState() == HintUiState::Hidden);
    run(c, t, 200, true, true);
    CHECK(c.uiState() == HintUiState::ExpandedWheel);
    CHECK(!c.setSuppressed(true));
    CHECK(c.uiState() == HintUiState::Hidden);
    CHECK(!c.wheelLine().empty());  // the pre-armed line stays ready
    c.setSuppressed(false);
    CHECK(c.uiState() == HintUiState::ExpandedWheel);
  }
  {
    RadioHintController c;
    int64_t t = 1000;
    setupStation(c, t);
    c.setMode(HintMode::Off);
    run(c, t, 200, true, true);
    CHECK(c.uiState() == HintUiState::Hidden);
    CHECK(c.buildViewModel().entries.empty());
    CHECK(c.wheelLine().empty());
  }
  // Conflict: the banner replaces the hints while open on our station.
  {
    RadioHintController c;
    int64_t t = 1000;
    HintCapabilities k = caps(true, PauseAction::Pause, true);
    k.inputConflict = true;
    k.conflictText = "Input conflict: pick one";
    c.setCapabilities(t, k);
    c.setInputId("a");
    run(c, t, 200, true, true);
    CHECK(c.uiState() == HintUiState::ConflictWarning);
    HintViewModel vm = c.buildViewModel();
    CHECK(vm.state == HintUiState::ConflictWarning);
    CHECK(vm.conflictBanner == "Input conflict: pick one");
    expectLine(NativeWheelHintAdapter().render(vm, HintStyle{}), "Input conflict: pick one", "conflict banner text");
    c.update(t, false, false, false);
    CHECK(c.uiState() == HintUiState::Hidden);
  }
}

static void testDevice() {
  RadioHintController c;
  int64_t t = 1000;
  setupStation(c, t);  // first device is immediate: PlayStation
  CHECK(c.device() == InputDevice::PlayStation);
  c.setDevice(1000, InputDevice::Xbox);
  CHECK(c.device() == InputDevice::PlayStation);  // not yet
  c.setDevice(1100, InputDevice::Xbox);
  CHECK(c.device() == InputDevice::PlayStation);  // 100 ms
  c.setDevice(1150, InputDevice::Xbox);
  CHECK(c.device() == InputDevice::Xbox);  // 150 ms: switched
  expectLine(c.wheelLine(), "[Y] Pause   [LT]/[RT] Skip   [LT]+[RT] Input", "xbox line");

  // A bounce back cancels a pending switch; a pending switch commits from update() alone.
  c.setDevice(2000, InputDevice::Kbm);
  c.setDevice(2100, InputDevice::Xbox);
  CHECK(c.device() == InputDevice::Xbox);
  c.setDevice(2200, InputDevice::Kbm);
  c.update(2300, false, false, false);
  CHECK(c.device() == InputDevice::Xbox);
  c.update(2360, false, false, false);
  CHECK(c.device() == InputDevice::Kbm);
  expectLine(c.wheelLine(), "[P] Pause   [<]/[>] Skip   [Tab] Input", "kbm line");
}

static void testChangedOnly() {
  RadioHintController c;
  int64_t t = 1000;
  CHECK(c.setCapabilities(t, caps(true, PauseAction::Pause, true)));  // "" -> expanded line
  CHECK(!c.setCapabilities(t, caps(true, PauseAction::Pause, true)));
  CHECK(!c.setInputId("a"));  // identity change, line unchanged
  CHECK(!c.setInputId("a"));
  CHECK(!c.setDevice(t, InputDevice::PlayStation));
  CHECK(!c.setMode(HintMode::Auto));
  CHECK(!c.onGesture(t, E::None));
  CHECK(!c.update(t + 100, false, false, false));
  CHECK(!c.setSuppressed(true));
  CHECK(!c.setSuppressed(false));
  CHECK(!c.setCustomOverride("", ""));
  HintCapabilities conflict = caps(true, PauseAction::Pause, true);
  conflict.inputConflict = true;  // the state changes, the wheel line does not
  c.setCapabilities(t, conflict);
  CHECK(!c.setCapabilities(t, conflict));
  CHECK(c.setMode(HintMode::Off));  // expanded line -> ""
  CHECK(c.wheelLine().empty());
  CHECK(c.setMode(HintMode::Always));
  expectLine(c.wheelLine(), "~INPUT_SCRIPT_RUP~ Pause   ~INPUT_SCRIPT_LT~/~INPUT_SCRIPT_RT~ Skip   ~INPUT_SCRIPT_LT~+~INPUT_SCRIPT_RT~ Input",
             "back on");
  CHECK(c.setCustomOverride("Custom", ""));
  CHECK(!c.setCustomOverride("Custom", ""));
}

static void testViewModel() {
  RadioHintController c;
  int64_t t = 1000;
  setupStation(c, t);
  c.setMode(HintMode::Always);
  run(c, t, 200, true, true);
  HintViewModel vm = c.buildViewModel();
  CHECK(vm.state == HintUiState::ExpandedWheel);
  CHECK(vm.device == InputDevice::PlayStation);
  CHECK(vm.maxVisible == 3);
  CHECK(vm.entries.size() == 3);
  if (vm.entries.size() == 3) {
    CHECK(vm.entries[0].action == HintAction::TogglePause && vm.entries[0].tier == HintTier::P0Core);
    CHECK(vm.entries[0].glyph == "~INPUT_SCRIPT_RUP~" && vm.entries[0].label == "Pause");
    CHECK(vm.entries[1].action == HintAction::SkipTrack && vm.entries[1].tier == HintTier::P0Core);
    CHECK(vm.entries[2].action == HintAction::NextInput && vm.entries[2].tier == HintTier::P1Secondary);
    CHECK(vm.entries[2].enabled);
  }
  NativeWheelHintAdapter a;
  expectLine(a.render(vm, HintStyle{}), "~INPUT_SCRIPT_RUP~ Pause   ~INPUT_SCRIPT_LT~/~INPUT_SCRIPT_RT~ Skip   ~INPUT_SCRIPT_LT~+~INPUT_SCRIPT_RT~ Input",
             "vm render");
}

// A sustained capability loss while collapsed commits without re-expanding; a later sustained
// recovery of that capability re-expands Auto.
static void testCapLossWhileCollapsed() {
  RadioHintController c;
  int64_t t = 1000;
  setupStation(c, t);  // skip, pause, both inputs
  collapse(c, t);
  CHECK(!c.isExpanded());

  run(c, t, 200, true, true);
  c.setCapabilities(t, caps(true, PauseAction::Pause, false));  // both inputs gone
  run(c, t, 1200, true, true);  // held > 1000 ms: committed
  CHECK(!c.isExpanded());       // stays compact
  CHECK(c.uiState() == HintUiState::CompactPill);

  c.setCapabilities(t, caps(true, PauseAction::Pause, true));  // both inputs back
  run(c, t, 900, true, true);  // 800 ms held at the last poll
  CHECK(!c.isExpanded());
  run(c, t, 200, true, true);  // 1000 ms held: re-expands
  CHECK(c.isExpanded());
  CHECK(c.uiState() == HintUiState::ExpandedWheel);
}

// One wheel session on our station, closed by the first poll after onMs (no poll in between).
static void exactSession(RadioHintController& c, int64_t& t, int64_t onMs) {
  c.update(t, true, true, false);
  c.update(t + onMs, false, false, false);
  t += onMs + 100;
}

// A session counts once it has settled for kMinSessionOnOursMs, even when the close is the first
// poll after that. Closed at 399 ms it does not count; closed at 400 ms it does.
static void testExactCloseSessions() {
  {  // closed at 399 ms: 0 opens, so two regular sessions leave Auto expanded
    RadioHintController c;
    int64_t t = 1000;
    setupStation(c, t);
    exactSession(c, t, 399);
    session(c, t);
    session(c, t);  // 2 opens
    CHECK(c.isExpanded());
  }
  {  // closed at 400 ms: 1 open, so the third session collapses
    RadioHintController c;
    int64_t t = 2000;
    setupStation(c, t);
    exactSession(c, t, 400);  // 1 open
    session(c, t);            // 2
    CHECK(c.isExpanded());
    session(c, t);            // 3: collapses
    CHECK(!c.isExpanded());
  }
  {  // three exact 400 ms sessions collapse Auto at the third close
    RadioHintController c;
    int64_t t = 3000;
    setupStation(c, t);
    exactSession(c, t, 400);
    exactSession(c, t, 400);
    CHECK(c.isExpanded());
    exactSession(c, t, 400);
    CHECK(!c.isExpanded());
  }
}

int main() {
  testParseAndNames();
  testGlyphs();
  testWheelLines();
  testAdapterDirect();
  testCustomOverrides();
  testAutoDisclosure();
  testCapLossWhileCollapsed();
  testExactCloseSessions();
  testUiStates();
  testDevice();
  testChangedOnly();
  testViewModel();
  if (g_fail) {
    std::fprintf(stderr, "radio_hint_test: %d failure(s)\n", g_fail);
    return 1;
  }
  std::printf("radio_hint_test: all passed\n");
  return 0;
}
