// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 ZackBeal
// TriggerGesture: L2 / R2 / L2+R2 on release, only from a press with the wheel open on our
// station, debounced release, long holds dropped, quick taps each count, triggers held when the
// wheel opens.
#include <cstdio>

#include "game/trigger_gesture.hpp"

using namespace sr;
using E = TriggerGesture::Event;
static int g_fail = 0;
#define CHECK(c) \
  do { if (!(c)) { std::fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); ++g_fail; } } while (0)

constexpr uint32_t L2 = TriggerGesture::kL2, R2 = TriggerGesture::kR2;

// Feeds `held` every 10 ms (the sink's poll with the wheel open) for `ms`; returns the last event that fired (None if none) and
// counts them in *n.
static E run(TriggerGesture& g, int64_t& t, int64_t ms, bool open, uint32_t held, int* n = nullptr) {
  E last = E::None;
  for (int64_t end = t + ms; t < end; t += 10) {
    const E e = g.feed(t, open, held);
    if (e != E::None) last = e, n && ++*n;
  }
  return last;
}

int main() {
  int64_t t = 1000;
  {  // R2 tap = next, L2 tap = previous; nothing fires while still held
    TriggerGesture g;
    run(g, t, 100, true, 0);
    CHECK(run(g, t, 100, true, R2) == E::None && g.active());
    CHECK(run(g, t, 100, true, 0) == E::Next);
    run(g, t, 400, true, 0);
    run(g, t, 60, true, L2);
    CHECK(run(g, t, 100, true, 0) == E::Previous);
  }
  {  // L2 + R2 = next channel, even pressed one after the other, and no skip first
    TriggerGesture g;
    run(g, t, 100, true, 0);
    int n = 0;
    run(g, t, 80, true, L2, &n);
    run(g, t, 80, true, L2 | R2, &n);
    run(g, t, 60, true, R2, &n);
    CHECK(run(g, t, 100, true, 0, &n) == E::NextChannel && n == 1);
  }
  {  // analog flicker: a short "up" inside a hold doesn't end the gesture
    TriggerGesture g;
    run(g, t, 100, true, 0);
    int n = 0;
    run(g, t, 60, true, R2, &n);
    run(g, t, 20, true, 0, &n);  // 20 ms up (< kReleaseMs)
    run(g, t, 60, true, L2 | R2, &n);
    CHECK(run(g, t, 100, true, 0, &n) == E::NextChannel && n == 1);
  }
  {  // a trigger held when the wheel opens (the gas) never fires, also not on its release
    TriggerGesture g;
    run(g, t, 200, false, R2);
    int n = 0;
    run(g, t, 300, true, R2, &n);
    run(g, t, 200, true, 0, &n);
    CHECK(n == 0);
    // the same when the caller only polls with the wheel open: first poll already held
    TriggerGesture g2;
    run(g2, t, 300, true, R2, &n);
    run(g2, t, 200, true, 0, &n);
    CHECK(n == 0);
    // ...but a new press afterwards works
    run(g2, t, 60, true, R2, &n);
    CHECK(run(g2, t, 100, true, 0, &n) == E::Next && n == 1);
  }
  {  // wheel closed or another station: nothing
    TriggerGesture g;
    int n = 0;
    run(g, t, 100, false, 0, &n);
    run(g, t, 60, false, R2, &n);
    run(g, t, 100, false, 0, &n);
    CHECK(n == 0);
  }
  {  // a gesture is dropped when the wheel closes before the release (no stale skip / input)
    TriggerGesture g;
    run(g, t, 100, true, 0);
    run(g, t, 60, true, R2);
    CHECK(run(g, t, 100, false, 0) == E::None && !g.active());
    // ...also for L2 + R2 (next channel) and no skip from the leftover mask on a later release
    TriggerGesture g2;
    run(g2, t, 100, true, 0);
    run(g2, t, 60, true, L2);
    run(g2, t, 60, true, L2 | R2);
    run(g2, t, 40, false, L2 | R2);  // wheel closes while both held
    int n = 0;
    run(g2, t, 100, true, 0, &n);
    CHECK(n == 0);
  }
  {  // a long hold (braking) is dropped; nothing until both triggers are up again
    TriggerGesture g;
    run(g, t, 100, true, 0);
    int n = 0;
    run(g, t, 1700, true, L2, &n);
    run(g, t, 200, true, L2 | R2, &n);  // pressing R2 too while still braking: still nothing
    run(g, t, 100, true, 0, &n);
    CHECK(n == 0);
    run(g, t, 60, true, R2, &n);
    CHECK(run(g, t, 100, true, 0, &n) == E::Next && n == 1);
  }
  {  // quick taps: each one is a skip (three R2 taps ~110 ms apart = three nexts), fired ~40 ms after release
    TriggerGesture g;
    run(g, t, 100, true, 0);
    int n = 0;
    for (int i = 0; i < 3; ++i) run(g, t, 60, true, R2, &n), run(g, t, 50, true, 0, &n);
    CHECK(n == 3);
    run(g, t, 60, true, L2, &n);
    CHECK(run(g, t, 50, true, 0, &n) == E::Previous && n == 4);
  }
  std::printf("%s (%d failure(s))\n", g_fail ? "FAILED" : "ok", g_fail);
  return g_fail ? 1 : 0;
}
