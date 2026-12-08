#pragma once
namespace sr {
// What VI-Patch's control port drives: the Spotify session or a test source.
class Controllable {
 public:
  virtual ~Controllable() = default;
  virtual void next() {}
  virtual void previous() {}
  virtual void setPaused(bool) {}
};
}  // namespace sr
