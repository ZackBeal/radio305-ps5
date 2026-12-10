#pragma once
namespace sr {
// What the wheel's triggers drive: Soloist, the station switch, or a test source.
class Controllable {
 public:
  virtual ~Controllable() = default;
  virtual void next() {}
  virtual void previous() {}
  virtual void setPaused(bool) {}
};
}  // namespace sr
