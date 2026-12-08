#pragma once
// Impersonates vi-radio.elf's sockets so VI-Patch drives us instead:
//   127.0.0.1:9118  lock. VI-Patch's player_running() == "9118 is bound". While we
//                   hold it, VI-Patch never starts its own player (also after its
//                   on-game-start "stop" + restart, because we don't exit on stop).
//   127.0.0.1:9112  text commands: next | prev | pause | resume | stop | vol N |
//                   mode X | folder N | status (reply line)
// If vi-radio.elf is already running, we send it "stop" and take the ports over.
#include <atomic>
#include <functional>
#include <string>
#include <thread>

namespace sr {

class VipatchControl {
 public:
  struct Handlers {
    std::function<void()> next, prev;
    std::function<void(bool paused)> setPaused;
    std::function<void(int volume)> setVolume;
    std::function<std::string()> status;
    std::function<void(int folder)> folder;  // L3 on the wheel: another folder of Custom
  };

  ~VipatchControl() { stop(); }
  bool start(Handlers h);
  void stop();

 private:
  void run();
  void handle(const std::string& cmd, const void* from, unsigned fromLen);

  Handlers h_;
  int lockFd_ = -1, ctlFd_ = -1;
  std::atomic<bool> running_{false};
  std::thread thread_;
};

}  // namespace sr
