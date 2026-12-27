// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 ZackBeal
#pragma once
// Wheel triggers for our station: L2 = previous, R2 = next, L2 + R2 together = next input,
// Triangle = play/pause.
//
// A gesture starts with a trigger pressed while the radio wheel is open on our station (a
// trigger already held when the wheel opens, e.g. the gas in a car, never starts one). It
// collects every trigger pressed until both are up, then fires once on release: that is what
// lets L2 + R2 mean something of its own without first firing a skip. "Up" must hold for
// kReleaseMs (the triggers are analog; their bits flicker near the threshold), and a gesture held
// longer than kMaxHoldMs is dropped (someone is braking, not skipping). Triangle is tracked on its own
// with the same timing rules, so it works while a trigger is held; if a trigger and Triangle complete
// on the same poll, the trigger event wins. No cooldown: the release debounce already rules out
// flicker, and quick taps are each a skip (live 2026-12-10: a 300 ms cooldown swallowed the
// second of two quick skips).
#include <cstdint>

namespace sr {

class TriggerGesture {
 public:
  enum class Event { None, Previous, Next, NextChannel, TogglePause };
  static constexpr uint32_t kL2 = 0x1, kR2 = 0x2, kTriangle = 0x10;  // pad held bits (L2/R2 live; Triangle 0x10 from CPad::Update)
  static constexpr int64_t kReleaseMs = 35, kMaxHoldMs = 1500;

  // One poll: the time, whether the wheel is open on our station, the pad's held word. The
  // caller may skip polls while the wheel is closed: whatever is held in the first poll with it
  // open counts as held before (not a press).
  Event feed(int64_t nowMs, bool wheelOnOurs, uint32_t held) {
    const uint32_t t = held & (kL2 | kR2), pause = held & kTriangle;
    if (wheelOnOurs && !wasOpen_) last_ = t, lastPause_ = pause;
    if (!wheelOnOurs && wasOpen_) active_ = false, mask_ = 0, pauseActive_ = false;  // wheel closed mid-hold: drop it
    wasOpen_ = wheelOnOurs;
    Event ev = Event::None;
    if (blocked_) {  // after a dropped long hold: nothing until both triggers are up
      if (!t) blocked_ = false;
    } else if (!active_) {
      if ((t & ~last_) && wheelOnOurs) active_ = true, mask_ = t, start_ = nowMs, upSince_ = -1;
    } else {
      mask_ |= t;
      if (t) {
        upSince_ = -1;
        if (nowMs - start_ > kMaxHoldMs) active_ = false, blocked_ = true;
      } else {
        if (upSince_ < 0) upSince_ = nowMs;
        if (nowMs - upSince_ >= kReleaseMs) {
          ev = mask_ == (kL2 | kR2) ? Event::NextChannel : mask_ == kR2 ? Event::Next : Event::Previous;
          active_ = false;
        }
      }
    }
    bool pauseFired = false;
    if (pauseBlocked_) {  // after a dropped long hold: nothing until Triangle is up
      if (!pause) pauseBlocked_ = false;
    } else if (!pauseActive_) {
      if ((pause && !lastPause_) && wheelOnOurs) pauseActive_ = true, pauseStart_ = nowMs, pauseUpSince_ = -1;
    } else {
      if (pause) {
        pauseUpSince_ = -1;
        if (nowMs - pauseStart_ > kMaxHoldMs) pauseActive_ = false, pauseBlocked_ = true;
      } else {
        if (pauseUpSince_ < 0) pauseUpSince_ = nowMs;
        if (nowMs - pauseUpSince_ >= kReleaseMs) pauseActive_ = false, pauseFired = true;
      }
    }
    last_ = t;
    lastPause_ = pause;
    if (ev == Event::None && pauseFired) ev = Event::TogglePause;  // trigger event wins on a shared poll
    return ev;
  }
  bool active() const { return active_ || pauseActive_; }

 private:
  bool active_ = false, blocked_ = false, wasOpen_ = false;
  bool pauseActive_ = false, pauseBlocked_ = false;
  uint32_t mask_ = 0, last_ = 0, lastPause_ = 0;
  int64_t start_ = 0, upSince_ = -1, pauseStart_ = 0, pauseUpSince_ = -1;
};

}  // namespace sr
