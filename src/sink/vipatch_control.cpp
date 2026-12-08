#include "vipatch_control.hpp"

#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>

#include <chrono>
#include <cstdlib>
#include <cstring>

#include "../game/vipatch_layout.hpp"
#include "../platform/platform.hpp"

namespace sr {

namespace {
sockaddr_in loopback(uint16_t port) {
  sockaddr_in a{};
  a.sin_family = AF_INET;
  a.sin_port = htons(port);
  a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
  return a;
}
int bindUdp(uint16_t port) {
  int s = socket(AF_INET, SOCK_DGRAM, 0);
  if (s < 0) return -1;
  sockaddr_in a = loopback(port);
  if (bind(s, reinterpret_cast<sockaddr*>(&a), sizeof a) != 0) {
    close(s);
    return -1;
  }
  return s;
}
void sendCmd(uint16_t port, const char* cmd) {
  int s = socket(AF_INET, SOCK_DGRAM, 0);
  if (s < 0) return;
  sockaddr_in a = loopback(port);
  sendto(s, cmd, std::strlen(cmd), 0, reinterpret_cast<sockaddr*>(&a), sizeof a);
  close(s);
}
}  // namespace

bool VipatchControl::start(Handlers h) {
  h_ = std::move(h);
  lockFd_ = bindUdp(vipatch::kLockPort);
  if (lockFd_ < 0) {
    // vi-radio.elf holds it: ask it to exit (its C_STOP path returns from main).
    logf("vi-patch: vi-radio.elf is running, asking it to stop");
    sendCmd(vipatch::kControlPort, "stop");
    for (int i = 0; i < 60 && lockFd_ < 0; ++i) {
      std::this_thread::sleep_for(std::chrono::milliseconds(50));
      lockFd_ = bindUdp(vipatch::kLockPort);
    }
    if (lockFd_ < 0) {
      logf("vi-patch: could not take port %u", vipatch::kLockPort);
      return false;
    }
  }
  for (int i = 0; i < 40 && ctlFd_ < 0; ++i) {
    ctlFd_ = bindUdp(vipatch::kControlPort);
    if (ctlFd_ < 0) std::this_thread::sleep_for(std::chrono::milliseconds(50));
  }
  if (ctlFd_ < 0) {
    logf("vi-patch: control port %u busy", vipatch::kControlPort);
    close(lockFd_);
    lockFd_ = -1;
    return false;
  }
  timeval tv{0, 200 * 1000};
  setsockopt(ctlFd_, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);
  running_ = true;
  thread_ = std::thread(&VipatchControl::run, this);
  logf("vi-patch: holding ports %u/%u (VI-Patch now drives spotify-radio)", vipatch::kLockPort,
       vipatch::kControlPort);
  return true;
}

void VipatchControl::stop() {
  if (!running_.exchange(false)) return;
  if (thread_.joinable()) thread_.join();
  if (ctlFd_ >= 0) close(ctlFd_);
  if (lockFd_ >= 0) close(lockFd_);
  ctlFd_ = lockFd_ = -1;
}

void VipatchControl::run() {
  char buf[256];
  while (running_) {
    sockaddr_in from{};
    socklen_t fl = sizeof from;
    ssize_t n = recvfrom(ctlFd_, buf, sizeof buf - 1, 0, reinterpret_cast<sockaddr*>(&from), &fl);
    if (n <= 0) continue;
    while (n && (buf[n - 1] == '\n' || buf[n - 1] == '\r')) --n;
    handle(std::string(buf, static_cast<size_t>(n)), &from, fl);
  }
}

void VipatchControl::handle(const std::string& c, const void* from, unsigned fromLen) {
  auto is = [&](const char* p) { return c.compare(0, std::strlen(p), p) == 0; };
  logf("vi-patch ctl: %s", c.c_str());
  if (is("next")) {
    if (h_.next) h_.next();
  } else if (is("prev")) {
    if (h_.prev) h_.prev();
  } else if (is("pause")) {
    if (h_.setPaused) h_.setPaused(true);
  } else if (is("resume")) {
    if (h_.setPaused) h_.setPaused(false);
  } else if (is("vol")) {
    if (h_.setVolume) h_.setVolume(std::atoi(c.c_str() + 3));
  } else if (is("folder")) {
    if (h_.folder) h_.folder(std::atoi(c.c_str() + 6));
  } else if (is("status")) {
    const std::string s = h_.status ? h_.status() : "playing";
    sendto(ctlFd_, s.data(), s.size(), 0, static_cast<const sockaddr*>(from), fromLen);
  }
  // "stop": ignored on purpose. VI-Patch sends it on game start to restart its own
  //   player; staying bound to 9118 makes it log "player still running" and leave us be.
  // "mode": VI-Patch's in-vehicle-only setting; the game itself decides that for us.
}

}  // namespace sr
