#pragma once
// SoloistLink: talks to Spotify Soloist's local WebSocket API (soloist --ws ADDR:PORT)
// when Soloist runs on the same console (port/slx). It does what the PC bridge did:
//   - follows playback_state / track_changed -> wheel label (title, artist) + cover art
//   - turns VI-Patch's wheel controls into Soloist commands (skip_next, skip_prev,
//     pause, play)
// Covers come over plain HTTP from i.scdn.co (the payload has no TLS); names are
// resolved with a tiny DNS client against `dns` because the payload sandbox has no
// resolver configuration.
#include <atomic>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "../sink/sinks.hpp"
#include "controllable.hpp"

namespace sr {

class SoloistLink final : public Controllable {
 public:
  SoloistLink(std::string wsHostPort, std::string dnsServer, std::vector<MetadataSink*> meta);
  ~SoloistLink() override;

  void next() override { command("skip_next"); }
  void previous() override { command("skip_prev"); }
  void setPaused(bool p) override { command(p ? "pause" : "play"); }

 private:
  void run();
  void handle(const std::string& text);
  void command(const char* name);
  void fetchCover(std::string url);

  std::string host_;
  uint16_t port_ = 9090;
  std::string dns_;
  std::vector<MetadataSink*> meta_;
  std::thread thread_;
  std::atomic<bool> running_{true};
  std::mutex wsMx_;
  int fd_ = -1;  // guarded by wsMx_ for writes
  std::string lastKey_, lastStatus_, lastCover_;
  std::atomic<uint32_t> coverGen_{0};  // newest cover request; older downloads are dropped
};

}  // namespace sr
