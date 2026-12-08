#include "cover_worker.hpp"

#include "../platform/platform.hpp"
#include "cover_art.hpp"

namespace sr {

CoverWorker::CoverWorker(Fetch fetch, Deliver deliver)
    : fetch_(std::move(fetch)), deliver_(std::move(deliver)), thread_(&CoverWorker::run, this) {}

CoverWorker::~CoverWorker() {
  {
    std::lock_guard<std::mutex> lk(mx_);
    stop_ = true;
  }
  cv_.notify_all();
  thread_.join();
}

void CoverWorker::request(const std::string& url) {
  if (url.empty()) return;
  {
    std::lock_guard<std::mutex> lk(mx_);
    if (url == last_ && pending_.empty()) return;  // same album as now: nothing to do
    pending_ = url;
  }
  cv_.notify_all();
}

void CoverWorker::run() {
  for (;;) {
    std::string url;
    {
      std::unique_lock<std::mutex> lk(mx_);
      cv_.wait(lk, [&] { return stop_ || !pending_.empty(); });
      if (stop_) return;
      url.swap(pending_);
    }
    std::vector<uint8_t> bytes, rgba;
    std::string err;
    if (!fetch_ || !fetch_(url, bytes)) {
      logf("cover: fetch failed: %s", url.c_str());
      continue;
    }
    if (!decodeCover(bytes.data(), bytes.size(), rgba, err)) {
      logf("cover: %s (%s)", err.c_str(), url.c_str());
      continue;
    }
    {
      std::lock_guard<std::mutex> lk(mx_);
      if (!pending_.empty()) continue;  // a newer track arrived meanwhile: skip this one
      last_ = url;
    }
    deliver_(rgba);
  }
}

}  // namespace sr
