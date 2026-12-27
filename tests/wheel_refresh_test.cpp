// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 ZackBeal
// WheelRefresh against a fake game: the queued-script-event manager with the wheel's queue in
// its second bucket, the radio manager's wheel list. Checked: nothing while the wheel is closed
// or busy, the slot lookup, the quiet rules (queue, pad, L2 / R2), the wheel's last event must
// select our station, the event + one count/head/tail write, served, taken back out after 2 s,
// off after 2 failures, a push by the game after ours, a broken queue, watch mode never writes.
#include <cstdio>
#include <cstring>
#include <map>

#include "game/game_memory.hpp"
#include "game/trigger_gesture.hpp"
#include "game/wheel_refresh.hpp"

using namespace sr;
static int g_fail = 0;
#define CHECK(c) \
  do { if (!(c)) { std::fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); ++g_fail; } } while (0)

namespace {
class Sparse final : public GameMemory {
 public:
  bool attach() override { return true; }
  bool attached() const override { return true; }
  bool read(uint64_t va, void* d, size_t n) override {
    auto* p = static_cast<uint8_t*>(d);
    for (size_t i = 0; i < n; ++i) {
      auto it = mem.find(va + i);
      p[i] = it == mem.end() ? 0 : it->second;
    }
    return true;
  }
  bool write(uint64_t va, const void* s, size_t n) override {
    for (size_t i = 0; i < n; ++i) mem[va + i] = static_cast<const uint8_t*>(s)[i];
    ++writes;
    return true;
  }
  template <class T> T get(uint64_t va) { T v{}; read(va, &v, sizeof v); return v; }
  template <class T> void put(uint64_t va, T v) { const int w = writes; write(va, &v, sizeof v); writes = w; }
  std::map<uint64_t, uint8_t> mem;
  int writes = 0;  // ours only (put() is the fake game)
};

using Q = WheelRefresh::Queue;
using E = WheelRefresh::Event;
constexpr uint64_t EVG = 0x1000, EVM = 0x20000, TAB = 0x30000, RING = 0x40000, RG = 0x2000, RM = 0x50000;
constexpr uint64_t SLOT = TAB + 0x210 + 0x10 + 3 * 0x20, OURS = 0xABC000;
constexpr uint32_t OLIST = 0x40, OWHEEL = 0x964, IDX = 22, CAP = 8;
constexpr uint64_t LIST = 0x0D2342B225F3C684ull;

void setup(Sparse& g, uint32_t head) {
  g.mem.clear(), g.writes = 0;
  g.put<uint64_t>(EVG, EVM);
  g.put<uint32_t>(EVM + 0x30, 0x20000002u);  // 2 buckets (the high bits aren't the count)
  g.put<uint64_t>(EVM + 0x38, TAB);
  for (int b = 0; b < 2; ++b)
    for (int s = 0; s < 16; ++s) g.put<uint8_t>(TAB + b * 0x210 + s, 0x80);  // empty
  g.put<uint8_t>(TAB + 0x210 + 3, 0x05);
  g.put<Q>(SLOT, Q{WheelRefresh::kListener, 0x10, CAP, 0, head, head, RING});
  g.put<E>(RING + ((head + CAP - 1) % CAP) * 24, E{WheelRefresh::kSelect, IDX, LIST, 0, 7});  // the wheel's own
  g.put<uint64_t>(RG, RM);
  g.put<uint32_t>(RM + OWHEEL, 23);
  for (uint32_t i = 0; i < 23; ++i) g.put<uint64_t>(RM + OLIST + i * 8, i == IDX ? OURS : 0x900000 + i * 0x100);
}
WheelRefresh::Addrs addrs() { return {EVG, RG, OLIST, OWHEEL}; }
// steps of 20 ms with the wheel open and the pad at rest
void run(WheelRefresh& w, double& t, double secs, bool open = true, uint32_t held = 0) {
  for (double end = t + secs; t < end; t += 0.02) w.step(t, open, OURS, held);
}
}  // namespace

int main() {
  Sparse g;
  double t = 100;
  {  // closed wheel: nothing read into action, nothing written; the request is dropped
    setup(g, 5);
    WheelRefresh w(g, addrs(), WheelRefresh::Mode::On);
    w.request();
    run(w, t, 1, false);
    run(w, t, 1);
    CHECK(g.writes == 0 && g.get<Q>(SLOT).count == 0);
  }
  {  // the normal case
    setup(g, 5);
    WheelRefresh w(g, addrs(), WheelRefresh::Mode::On);
    run(w, t, 0.1);  // slot found (2 buckets), wheel just opened
    w.request();
    run(w, t, 0.06);
    CHECK(g.writes == 0);  // not quiet long enough yet
    run(w, t, 0.2);
    const Q q = g.get<Q>(SLOT);
    const E e = g.get<E>(RING + 5 * 24);
    CHECK(q.count == 1 && q.head == 5 && q.tail == 6 && g.writes == 2);
    CHECK(e.id == WheelRefresh::kSelect && e.index == IDX && e.list == LIST && e.arg == 7 && e.zero == 0);
    // the game serves it
    g.put<Q>(SLOT, Q{WheelRefresh::kListener, 0x10, CAP, 0, 6, 6, RING});
    run(w, t, 0.04);
    CHECK(w.served() == 1);
    // the same text again needs a new request: nothing more
    run(w, t, 1);
    CHECK(g.writes == 2);
    // a second change: the wheel's last event is now ours at 5; sent at 6 -> 7 (wraps later)
    w.request();
    run(w, t, 0.3);
    CHECK(g.get<Q>(SLOT).tail == 7 && g.writes == 4);
  }
  {  // the pad: a button held, or L2/R2 down, holds it back
    setup(g, 2);
    WheelRefresh w(g, addrs(), WheelRefresh::Mode::On);
    run(w, t, 0.1);
    w.request();
    run(w, t, 1, true, 0x2);  // R2 held
    CHECK(g.writes == 0);
    run(w, t, 0.3, true, 0x4000);  // another button held steadily, L2/R2 up: fine after 150 ms
    CHECK(g.writes == 2);
  }
  {  // Triangle (play/pause) held holds the refresh back; once up and quiet it goes through
    static_assert(TriggerGesture::kTriangle == 0x10, "Triangle bit");
    setup(g, 2);
    WheelRefresh w(g, addrs(), WheelRefresh::Mode::On);
    run(w, t, 0.1);
    w.request();
    run(w, t, 1, true, TriggerGesture::kTriangle);  // Triangle held
    CHECK(g.writes == 0);
    run(w, t, 0.1, true, 0);  // Triangle up, not quiet long enough yet
    CHECK(g.writes == 0);
    run(w, t, 0.3, true, 0);  // quiet window passed: refresh proceeds
    CHECK(g.writes == 2);
    // the game serves it
    g.put<Q>(SLOT, Q{WheelRefresh::kListener, 0x10, CAP, 0, 3, 3, RING});
    run(w, t, 0.04);
    CHECK(w.served() == 1);
    // an unrelated steady button still does not hold it back
    const int wr = g.writes;
    w.request();
    run(w, t, 0.4, true, 0x4000);
    CHECK(g.writes == wr + 2);
    // the old L3 bit (0x200) held steadily is ignored too: it does not hold it back after the quiet window
    const int wr2 = g.writes;
    g.put<Q>(SLOT, Q{WheelRefresh::kListener, 0x10, CAP, 0, 4, 4, RING});
    run(w, t, 0.04);
    w.request();
    run(w, t, 0.8, true, 0x200);
    CHECK(g.writes == wr2 + 2);
  }
  {  // the wheel's last event selects another station: no refresh, request dropped
    setup(g, 5);
    g.put<E>(RING + 4 * 24, E{WheelRefresh::kSelect, IDX - 1, LIST, 0, 7});
    WheelRefresh w(g, addrs(), WheelRefresh::Mode::On);
    run(w, t, 0.1);
    w.request();
    run(w, t, 1);
    CHECK(g.writes == 0);
  }
  {  // a broken queue (empty, head != tail): left alone
    setup(g, 5);
    g.put<Q>(SLOT, Q{WheelRefresh::kListener, 0x10, CAP, 0, 5, 3, RING});
    WheelRefresh w(g, addrs(), WheelRefresh::Mode::On);
    run(w, t, 0.1);
    w.request();
    run(w, t, 1);
    CHECK(g.writes == 0);
  }
  {  // not served in 2 s: taken back out; twice = off
    setup(g, 0);
    WheelRefresh w(g, addrs(), WheelRefresh::Mode::On);
    run(w, t, 0.1);
    w.request();
    run(w, t, 0.3);
    CHECK(g.get<Q>(SLOT).count == 1 && g.get<Q>(SLOT).tail == 1);
    run(w, t, 2.1);
    CHECK(g.get<Q>(SLOT).count == 0 && g.get<Q>(SLOT).head == 0 && g.get<Q>(SLOT).tail == 0 && !w.off());
    w.request();
    run(w, t, 2.5);
    CHECK(w.off());
    const int wr = g.writes;
    w.request();
    run(w, t, 1);
    CHECK(g.writes == wr);
  }
  {  // the game pushes after ours (the player moved): theirs follows ours, we step aside
    setup(g, 5);
    WheelRefresh w(g, addrs(), WheelRefresh::Mode::On);
    run(w, t, 0.1);
    w.request();
    run(w, t, 0.3);
    g.put<Q>(SLOT, Q{WheelRefresh::kListener, 0x10, CAP, 2, 5, 7, RING});
    const int wr = g.writes;
    run(w, t, 3);
    CHECK(g.writes == wr && !w.off() && g.get<Q>(SLOT).count == 2);
  }
  {  // watch: never writes
    setup(g, 5);
    WheelRefresh w(g, addrs(), WheelRefresh::Mode::Watch);
    run(w, t, 0.1);
    w.request();
    run(w, t, 2);
    CHECK(g.writes == 0);
  }
  {  // no queue for the wheel (yet): keeps looking, writes nothing
    setup(g, 5);
    g.put<uint8_t>(TAB + 0x210 + 3, 0x80);
    WheelRefresh w(g, addrs(), WheelRefresh::Mode::On);
    w.request();
    run(w, t, 1);
    CHECK(g.writes == 0);
  }
  std::printf("%s (%d failure(s))\n", g_fail ? "FAILED" : "ok", g_fail);
  return g_fail ? 1 : 0;
}
