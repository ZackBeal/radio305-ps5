#include "vipatch_sink.hpp"

#include <chrono>
#include <cstring>

#include "../art/cover_art.hpp"
#include "../game/vipatch_layout.hpp"
#include "../platform/platform.hpp"

namespace sr {

namespace vp = vipatch;

namespace {
double nowS() {
  using namespace std::chrono;
  return duration<double>(steady_clock::now().time_since_epoch()).count();
}
// Cut at a UTF-8 boundary so the game never sees half a code point.
void utf8Truncate(std::string& s, size_t max) {
  if (s.size() <= max) return;
  size_t n = max;
  while (n > 0 && (static_cast<unsigned char>(s[n]) & 0xC0) == 0x80) --n;
  s.resize(n);
}
// '~' starts game text tokens (~n~, ~r~ ...): keep it out of song names.
std::string clean(std::string s) {
  for (auto& c : s) {
    if (c == '~') c = '-';
    else if (c == '\n' || c == '\r') c = ' ';
  }
  return s;
}
}  // namespace

AudioFormat VipatchSink::format() const { return {vp::kSampleRate, 2}; }

std::string VipatchSink::formatLabel(const std::string& station, const std::string& title,
                                     const std::string& artist) {
  // Same shape as vi-radio.elf: station, title, artist (if any), each line capped.
  auto part = [](std::string s, size_t cap) {
    s = clean(std::move(s));
    utf8Truncate(s, cap);
    return s;
  };
  std::string out = part(station, 16) + "~n~" + part(title, 36);
  if (!artist.empty()) out += "~n~" + part(artist, 20);
  utf8Truncate(out, vp::kTitleMax);
  return out;
}

void VipatchSink::onNowPlaying(const NowPlaying& np) {
  std::lock_guard<std::mutex> lk(titleMx_);
  title_ = formatLabel(station_, np.title, np.artist);
  titleDirty_ = true;
}

void VipatchSink::onCoverArt(const std::vector<uint8_t>& rgba) {
  if (rgba.size() != kIconBytes) return;
  std::lock_guard<std::mutex> lk(coverMx_);
  cover_ = rgba;
  coverDirty_ = true;
}

// Follows VI-Patch's own checks (ic_check_tex, tex_dims_ok, ip_alive_k,
// ip_folder_changed) before touching anything. 0 = not available right now.
uint64_t VipatchSink::locateIconPixels() {
  const uint64_t B = vp::kEbootBase;
  uint64_t cur = 0;
  if (!mem_.read(B + vp::kRvaIpCur, &cur, 8) || !cur) return 0;  // VI-Patch icon not handed out
  const uint64_t ent0 = B + vp::kRvaIpEnt0;
  if (cur < ent0 || (cur - ent0) % vp::kIpEntStride || (cur - ent0) / vp::kIpEntStride >= vp::kIpMaxEntries)
    return 0;
  uint64_t e[3] = {};  // grc, img, uitex
  if (!mem_.read(cur, e, sizeof e) || !e[0] || !e[1] || !e[2]) return 0;
  uint64_t link = 0, vt = 0, p60 = 0, grc = 0;
  if (!mem_.read(e[1] + 0x10, &link, 8) || link != e[2]) return 0;
  if (!mem_.read(e[2], &vt, 8) || vt != B + vp::kRvaUiTexVtable) return 0;
  if (!mem_.read(e[2] + 0x60, &p60, 8) || !p60 || !mem_.read(p60, &grc, 8) || grc != e[0]) return 0;
  uint16_t wh[2] = {}, rc = 0;
  if (grc < 0x100000000ull || (grc & 7) || !mem_.read(grc + vp::kGrcDims, wh, 4) || wh[0] != 128 || wh[1] != 128)
    return 0;
  if (!mem_.read(grc + vp::kGrcRefcount, &rc, 2) || rc < 1) return 0;  // must still be pinned
  uint64_t px = 0;
  if (!mem_.read(grc + vp::kGrcPixels, &px, 8) || px < 0x100000000ull || (px & 0xFF)) return 0;
  return px;
}

void VipatchSink::iconTick(double now) {
  if (now < nextIconCheck_) return;
  nextIconCheck_ = now + 0.5;
  std::vector<uint8_t> cover;
  {
    std::lock_guard<std::mutex> lk(coverMx_);
    if (cover_.empty()) return;
    cover = cover_;
  }
  const uint64_t px = locateIconPixels();
  if (!px) {
    if (!iconWarned_) logf("vi-patch: wheel icon not available yet (VI-Patch builds it after the wheel is first opened)");
    iconWarned_ = true;
    iconMem_ = 0;
    return;
  }
  iconWarned_ = false;
  bool write = coverDirty_.exchange(false) || px != iconMem_;
  if (!write) {
    // Re-assert if something else (VI-Patch folder switch, a rebuilt texture) changed it.
    uint8_t row[vp::kIconPitch];
    write = !mem_.read(px, row, sizeof row) || std::memcmp(row, cover.data(), sizeof row) != 0;
  }
  if (!write) return;
  if (!mem_.write(px, cover.data(), cover.size())) {
    logf("vi-patch: icon write failed");
    iconMem_ = 0;
    return;
  }
  if (px != iconMem_) logf("vi-patch: wheel icon pixels at %llx", static_cast<unsigned long long>(px));
  iconMem_ = px;
  iconWrites_++;
  logf("vi-patch: album art written to the wheel icon");
}

bool VipatchSink::start(PcmPipeline& pipe) {
  pipe_ = &pipe;
  {
    std::lock_guard<std::mutex> lk(titleMx_);
    if (title_.empty()) title_ = station_;
  }
  scratch_.resize(vp::kHighWater * 2);
  seenFlushGen_ = pipe.flushGeneration();
  running_ = true;
  thread_ = std::thread(&VipatchSink::run, this);
  logf("vi-patch: sink started, waiting for %s + VI-Patch radio inject", vp::kTitleId);
  return true;
}

void VipatchSink::stop() {
  if (!running_.exchange(false)) return;
  if (thread_.joinable()) thread_.join();
}

void VipatchSink::run() {
  while (running_) {
    tick();
    std::this_thread::sleep_for(std::chrono::milliseconds(10));
  }
}

void VipatchSink::writeGain() {
  const float g = static_cast<float>(volume_.load()) / 100.0f / 32768.0f;
  mem_.write(vp::kEbootBase + vp::kRvaState + vp::kOffGain, &g, sizeof g);
  gainDirty_ = false;
}

void VipatchSink::writeTitle() {
  std::string t;
  {
    std::lock_guard<std::mutex> lk(titleMx_);
    t = title_;
  }
  mem_.write(vp::kEbootBase + vp::kRvaTitle, t.c_str(), t.size() + 1);
  titleDirty_ = false;
}

bool VipatchSink::writeFrames(const int16_t* frames, uint32_t n) {
  while (n) {
    const uint32_t at = w_ & (vp::kRingFrames - 1);
    const uint32_t k = std::min(n, vp::kRingFrames - at);
    if (!mem_.write(ring_ + vp::kRingHeader + static_cast<uint64_t>(at) * 4, frames, size_t(k) * 4))
      return false;
    w_ += k;
    frames += size_t(k) * 2;
    n -= k;
  }
  return mem_.write(vp::kEbootBase + vp::kRvaState + vp::kOffWpos, &w_, sizeof w_);
}

void VipatchSink::tick() {
  const double t = nowS();
  if (!mem_.attached()) {
    ring_ = 0;
    haveClock_ = false;
    if (t >= nextAttach_) {
      nextAttach_ = t + 3.0;
      if (mem_.attach()) logf("vi-patch: game attached");
    }
    return;
  }

  vp::RiState st{};
  if (!mem_.read(vp::kEbootBase + vp::kRvaState, &st, sizeof st) || st.ver != vp::kMagic || !st.ring) {
    if (ring_) logf("vi-patch: ring gone (game restarted or VI-Patch not installed)");
    ring_ = 0;
    // A closed game's pid can keep "reading" (zeros) on the PS5, so attached() alone
    // doesn't notice a restart: look the game up again while there is no ring.
    if (t >= nextAttach_) {
      nextAttach_ = t + 3.0;
      mem_.attach();
    }
    return;
  }
  if (st.ring != ring_) {  // new ring (game start): continue where the hook reads
    ring_ = st.ring;
    w_ = st.rpos;
    mem_.write(vp::kEbootBase + vp::kRvaState + vp::kOffWpos, &w_, sizeof w_);
    gainDirty_ = titleDirty_ = true;
    haveClock_ = false;
    logf("vi-patch: ring %llx ready, read pos %u, station id %u",
         static_cast<unsigned long long>(ring_), st.rpos, st.target);
    std::function<void()> cb;
    {
      std::lock_guard<std::mutex> lk(ringCbMx_);
      cb = onRingReady_;
    }
    if (cb) cb();
  }
  if (gainDirty_) writeGain();
  // The game can clear the staging text: rewrite it now and then.
  if (titleDirty_ || t >= nextTitleRefresh_) {
    writeTitle();
    nextTitleRefresh_ = t + 5.0;
  }

  iconTick(t);
  if (diag_) diagTick(t);

  // Spotify skip/seek -> drop what the game has queued as well.
  if (!audio_) return;  // metadata only (sink=native carries the audio)

  const uint64_t gen = pipe_->flushGeneration();
  if (gen != seenFlushGen_) {
    seenFlushGen_ = gen;
    uint32_t req = st.flushreq + 1;
    mem_.write(vp::kEbootBase + vp::kRvaState + vp::kOffFlushReq, &req, sizeof req);
  }

  uint32_t queued = w_ - st.rpos;
  if (queued > vp::kRingFrames) {  // hook restarted from scratch: follow it
    w_ = st.rpos;
    mem_.write(vp::kEbootBase + vp::kRvaState + vp::kOffWpos, &w_, sizeof w_);
    queued = 0;
  }

  // Off-air detection (same idea as vi-radio's live broadcast): the hook stops taking
  // audio while game time keeps going -> nobody is tuned to us. If game time stops
  // too, it's the pause menu, and we hold the song.
  uint32_t ms = 0;
  if (mem_.read(vp::kEbootBase + vp::kRvaGameMs, &ms, sizeof ms)) {
    if (!haveClock_) {
      haveClock_ = true;
      lastRpos_ = st.rpos;
      lastRposMs_ = drainMs_ = ms;
      offAir_ = false;
    } else if (st.rpos != lastRpos_) {
      if (offAir_) logf("vi-patch: back on air");
      lastRpos_ = st.rpos;
      lastRposMs_ = ms;
      offAir_ = false;
    } else if (!offAir_ && queued >= vp::kHighWater / 2 && ms - lastRposMs_ > 1500) {
      offAir_ = true;
      drainMs_ = ms;
      logf("vi-patch: off air (station not tuned), station keeps running");
    } else if (queued < vp::kHighWater / 2) {
      lastRposMs_ = ms;  // we are behind, not them
    }
  }

  if (!gateOpen_) return;

  if (offAir_) {
    // Keep the station "live": consume at game-time rate without writing.
    const uint32_t elapsed = ms - drainMs_;
    drainMs_ = ms;
    size_t frames = std::min<size_t>(size_t(elapsed) * vp::kSampleRate / 1000, scratch_.size() / 2);
    if (frames) pipe_->pullAvailable(scratch_.data(), frames);
    return;
  }

  if (queued < vp::kHighWater) {
    const size_t got = pipe_->pullAvailable(scratch_.data(), vp::kHighWater - queued);
    if (got) leveler_.process(scratch_.data(), got);
    if (got && !writeFrames(scratch_.data(), static_cast<uint32_t>(got))) {
      logf("vi-patch: ring write failed");
      ring_ = 0;
    }
  }
}

void VipatchSink::diagTick(double now) {
  if (now < nextDiag_) return;
  nextDiag_ = now + 0.5;
  const uint64_t base = vp::kEbootBase;
  uint64_t radio = 0, veh = 0, station = 0, emitter = 0;
  uint8_t on = 0;
  uint16_t sid = 0xFFFF;
  mem_.read(base + vp::kRvaRadioObjPtr, &radio, 8);
  if (radio) {
    mem_.read(radio + vp::kOffRadioVehicle, &veh, 8);
    mem_.read(radio + vp::kOffRadioStation, &station, 8);
    mem_.read(radio + vp::kOffRadioEmitter, &emitter, 8);
    mem_.read(radio + vp::kOffRadioOn, &on, 1);
    if (station) mem_.read(station + vp::kOffStationSoundId, &sid, 2);
  }
  vp::RiState st{};
  mem_.read(base + vp::kRvaState, &st, sizeof st);
  uint32_t c[4] = {0, 0, 0, 0};
  mem_.read(base + vp::kRvaState + vp::kOffCounters, c, sizeof c);
  char line[256];
  std::snprintf(line, sizeof line, "radio %llx vehicle %llx station %llx (sound id %u%s) emitter %llx on %u",
                (unsigned long long)radio, (unsigned long long)veh, (unsigned long long)station, sid,
                sid == st.target ? " = Custom" : "", (unsigned long long)emitter, on);
  if (line != lastDiag_) {
    logf("diag: %s", line);
    lastDiag_ = line;
  }
  if (now >= nextDiagRate_) {
    logf("diag: hook calls +%u hits +%u (2 s), read pos +%u frames, off air %d", c[0] - lastCalls_, c[1] - lastHits_,
         st.rpos - lastRpos_d_, int(offAir_));
    lastCalls_ = c[0], lastHits_ = c[1], lastRpos_d_ = st.rpos;
    nextDiagRate_ = now + 2.0;
  }
}

}  // namespace sr
