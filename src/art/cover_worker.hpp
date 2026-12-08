#pragma once
// Fetches + decodes album art on its own thread (never on cspot's or the audio
// thread). Latest request wins: skipping through tracks only decodes the last one.
#include <condition_variable>
#include <functional>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace sr {

class CoverWorker {
 public:
  // fetch: URL -> encoded image bytes (HTTPS via bell::HTTPClient on the console).
  using Fetch = std::function<bool(const std::string& url, std::vector<uint8_t>& bytes)>;
  // deliver: 128x128 RGBA, called on the worker thread.
  using Deliver = std::function<void(const std::vector<uint8_t>& rgba)>;

  CoverWorker(Fetch fetch, Deliver deliver);
  ~CoverWorker();
  void request(const std::string& url);  // empty url: ignored

 private:
  void run();
  Fetch fetch_;
  Deliver deliver_;
  std::mutex mx_;
  std::condition_variable cv_;
  std::string pending_, last_;
  bool stop_ = false;
  std::thread thread_;
};

}  // namespace sr
