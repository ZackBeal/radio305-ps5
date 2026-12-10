#include "song_notifier.hpp"

namespace sr {

SongNotifier::SongNotifier(std::function<void(const std::string&)> send, double settleS)
    : send_(std::move(send)),
      settle_(std::chrono::duration_cast<Clock::duration>(std::chrono::duration<double>(settleS))) {
  thread_ = std::thread([this] { run(); });
}

SongNotifier::~SongNotifier() {
  {
    std::lock_guard<std::mutex> l(mu_);
    stop_ = true;
  }
  cv_.notify_all();
  thread_.join();
}

std::string SongNotifier::text(const NowPlaying& np) {
  std::string t = "\xE2\x99\xAB " + np.title;  // ♫
  if (!np.artist.empty()) t += " \xE2\x80\x94 " + np.artist;  // —
  return t;
}

void SongNotifier::onNowPlaying(const NowPlaying& np) {
  std::lock_guard<std::mutex> l(mu_);
  if (np.trackId.empty() || np.title.empty()) {  // a status line, or nothing loaded
    havePending_ = false;
    return;
  }
  if (havePending_ && np.trackId == pending_.trackId) {  // the same song again: keep its timer
    pending_ = np;
    return;
  }
  if (!havePending_ && np.trackId == announced_) return;  // already announced, still current
  pending_ = np, havePending_ = true, since_ = Clock::now();
  cv_.notify_all();
}

void SongNotifier::run() {
  std::unique_lock<std::mutex> l(mu_);
  while (!stop_) {
    if (!havePending_) {
      cv_.wait(l);
      continue;
    }
    const Clock::time_point due = since_ + settle_;
    if (Clock::now() < due) {
      cv_.wait_until(l, due);
      continue;  // (re-check: it may have changed or been cancelled meanwhile)
    }
    const NowPlaying np = pending_;
    havePending_ = false;
    if (np.trackId == announced_) continue;
    announced_ = np.trackId;
    l.unlock();
    send_(text(np));
    l.lock();
  }
}

}  // namespace sr
