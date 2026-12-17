// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 ZackBeal
#ifndef SR_ART_ONLINE_COVERS_CANCEL_HPP
#define SR_ART_ONLINE_COVERS_CANCEL_HPP
// Shared stop state for in-flight lookups, set by StationSwitch before it joins its art thread.
// Kept out of the public headers so the class ABI stays put; the functions are inline so each
// target links without pulling in the other TU.
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <mutex>

namespace sr {

namespace online_covers_cancel {
struct State {
  std::mutex mx;
  std::condition_variable cv;
  std::atomic<bool> stop{false};
};
inline State& state() {
  static State s;
  return s;
}
inline void requestStop() {
  State& s = state();
  {
    std::lock_guard<std::mutex> l(s.mx);
    s.stop.store(true, std::memory_order_release);
  }
  s.cv.notify_all();
}
inline void resetStop() { state().stop.store(false, std::memory_order_release); }
inline bool stopping() { return state().stop.load(std::memory_order_acquire); }
// Waits up to `seconds`; returns false as soon as a stop is requested.
inline bool waitSeconds(double seconds) {
  State& s = state();
  std::unique_lock<std::mutex> l(s.mx);
  if (s.stop.load(std::memory_order_acquire)) return false;
  s.cv.wait_for(l, std::chrono::duration<double>(seconds),
                [&] { return s.stop.load(std::memory_order_acquire); });
  return !s.stop.load(std::memory_order_acquire);
}
}  // namespace online_covers_cancel

}  // namespace sr

#endif  // SR_ART_ONLINE_COVERS_CANCEL_HPP
