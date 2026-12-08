// Modeled on cspot's targets/cli/main.cpp + CliPlayer.cpp (feelfreelinux/cspot
// master). Pin a cspot commit; if the API drifts, this is the only file to fix.
#include "spotify_session.hpp"

#include <BellHTTPServer.h>
#include <BellLogger.h>
#include <HTTPClient.h>
#include <BellUtils.h>
#include <CSpotContext.h>
#include <LoginBlob.h>
#include <MDNSService.h>
#include <SpircHandler.h>
#include <TrackPlayer.h>
#include <TrackQueue.h>
#include <civetweb.h>

#include <cerrno>
#include <cstring>
#include <thread>
#include <chrono>
#include <atomic>
#include <condition_variable>
#include <cstdarg>
#include <cstdio>
#include <map>
#include <mutex>
#include <nlohmann/json.hpp>

#include "../art/cover_worker.hpp"
#include "../platform/platform.hpp"

namespace sr {

namespace {

// Routes cspot/bell's BELL_LOG/CSPOT_LOG into our log file (debug level dropped: too chatty).
class SrBellLogger final : public bell::AbstractLogger {
 public:
  static inline std::atomic<bool> verbose{false};
  void debug(std::string, int, std::string sub, const char* fmt, ...) override {
    if (!verbose) return;
    va_list ap; va_start(ap, fmt); emit("D", sub, fmt, ap); va_end(ap);
  }
  void error(std::string, int, std::string sub, const char* fmt, ...) override {
    va_list ap; va_start(ap, fmt); emit("E", sub, fmt, ap); va_end(ap);
  }
  void info(std::string, int, std::string sub, const char* fmt, ...) override {
    va_list ap; va_start(ap, fmt); emit("I", sub, fmt, ap); va_end(ap);
  }

 private:
  static void emit(const char* lvl, const std::string& sub, const char* fmt, va_list ap) {
    char buf[512];
    std::vsnprintf(buf, sizeof buf, fmt, ap);
    logf("cspot %s [%s] %s", lvl, sub.c_str(), buf);
  }
};

void installBellLogger() {
  static std::once_flag once;
  std::call_once(once, [] { bell::registerLogger(std::make_unique<SrBellLogger>()); });
}

std::string credentialsPath() { return std::string(kDataDir) + "/credentials.json"; }

// Blocks until the Spotify app on the LAN pushes credentials via Zeroconf.
// Same protocol as cspot's ZeroconfAuthenticator.
void waitForZeroconf(const SessionConfig& cfg, std::shared_ptr<cspot::LoginBlob> blob) {
  std::mutex m;
  std::condition_variable cv;
  bool got = false;

  auto server = std::make_unique<bell::BellHTTPServer>(cfg.zeroconfPort);
  server->registerGet("/spotify_info", [&](struct mg_connection*) {
    return server->makeJsonResponse(blob->buildZeroconfInfo());
  });
  server->registerPost("/spotify_info", [&](struct mg_connection* conn) {
    nlohmann::json obj;
    obj["status"] = 101;
    obj["spotifyError"] = 0;
    obj["statusString"] = "ERROR-OK";
    auto* ri = mg_get_request_info(conn);
    if (ri->content_length > 0) {
      std::string body(ri->content_length, '\0');
      mg_read(conn, body.data(), ri->content_length);
      mg_header hd[10];
      int n = mg_split_form_urlencoded(body.data(), hd, 10);
      std::map<std::string, std::string> q;
      for (int i = 0; i < n; i++) q[hd[i].name] = hd[i].value;
      blob->loadZeroconfQuery(q);
      {
        std::lock_guard<std::mutex> lk(m);
        got = true;
      }
      cv.notify_all();
    }
    return server->makeJsonResponse(obj.dump());
  });

  // NOTE: the PS5 OS may already own UDP 5353. If phones can't see the device,
  // see README §2 "Zeroconf fallback".
  // Keep the handle: destroying it unregisters the service and stops the mDNS responder.
  auto mdns = bell::MDNSService::registerService(blob->getDeviceName(), "_spotify-connect", "_tcp", "",
                                     cfg.zeroconfPort,
                                     {{"VERSION", "1.0"}, {"CPath", "/spotify_info"}, {"Stack", "SP"}});

  if (!mdns) logf("zeroconf: mDNS advertisement failed (UDP 5353 taken?)");
  notify("Spotify Radio: open Spotify on your phone and pick \"" + cfg.deviceName + "\"");
  std::unique_lock<std::mutex> lk(m);
  cv.wait(lk, [&] { return got; });
  // TODO: keep the zeroconf server alive after login so the phone can re-claim
  // the device; for now it's torn down once we have credentials.
}

}  // namespace

SpotifySession::SpotifySession(SessionConfig cfg, PcmPipeline& pipe,
                               std::vector<MetadataSink*> metaSinks)
    : cfg_(std::move(cfg)), pipe_(pipe), meta_(std::move(metaSinks)) {}

SpotifySession::~SpotifySession() = default;

bool SpotifySession::run() {
  ensureDir(kDataDir);
  installBellLogger();
  SrBellLogger::verbose = cfg_.debug;
  auto blob = std::make_shared<cspot::LoginBlob>(cfg_.deviceName);

  std::string stored;
  const bool haveStored = readFile(credentialsPath(), stored);
  if (haveStored) {
    blob->loadJson(stored);
  } else {
    waitForZeroconf(cfg_, blob);
  }

  // Connect + authenticate. cspot throws on network errors; retry here so a
  // Zeroconf login (which we can't replay) isn't lost to one bad connection.
  std::shared_ptr<cspot::Context> ctx;
  for (int attempt = 1; attempt <= 4 && running_; ++attempt) {
    try {
      ctx = cspot::Context::createFromBlob(blob);
      // TODO: map cfg_.bitrate -> ctx->config.audioFormat (AudioFormat_OGG_VORBIS_320 etc.)
      ctx->session->connectWithRandomAp();
      ctx->config.authData = ctx->session->authenticate(blob);
      break;
    } catch (const std::exception& e) {
      logf("spotify: connect attempt %d failed: %s (errno %d %s)", attempt, e.what(), errno,
           std::strerror(errno));
      ctx.reset();
      std::this_thread::sleep_for(std::chrono::seconds(2 * attempt));
    }
  }
  if (!ctx) return false;
  if (ctx->config.authData.empty()) {
    logf("authentication failed");
    if (haveStored) {
      // Stale/revoked credentials: drop them so next attempt goes through Zeroconf.
      std::remove(credentialsPath().c_str());
    }
    return false;
  }
  writeFilePrivate(credentialsPath(), ctx->getCredentialsJson());
  notify("Spotify Radio: connected");

  // Album art -> wheel icon. cspot gives https://i.scdn.co/image/<id> for the
  // cover group's image[0] (may be the 64 px one; TODO: pick the largest).
  CoverWorker covers(
      [](const std::string& url, std::vector<uint8_t>& out) {
        auto resp = bell::HTTPClient::get(url);
        if (!resp) return false;
        out = resp->bytes();
        return !out.empty();
      },
      [this](const std::vector<uint8_t>& rgba) {
        for (auto* s : meta_) s->onCoverArt(rgba);
      });

  auto handler = std::make_shared<cspot::SpircHandler>(ctx);
  {
    std::lock_guard<std::mutex> lk(hmx_);
    handler_ = handler;
  }

  handler->getTrackPlayer()->setDataCallback(
      [this](uint8_t* data, size_t bytes, std::string_view /*trackId*/) -> size_t {
        // Partial consumption is fine: TrackPlayer re-offers the rest. Returning
        // 0 while the ring is full is our backpressure into cspot.
        return pipe_.pushInput(data, bytes);
      });

  handler->setEventHandler([this, &covers](std::unique_ptr<cspot::SpircHandler::Event> ev) {
    using ET = cspot::SpircHandler::EventType;
    switch (ev->eventType) {
      case ET::TRACK_INFO: {
        const auto& ti = std::get<cspot::TrackInfo>(ev->data);
        NowPlaying np{ti.name, ti.artist, ti.album, ti.imageUrl, ti.trackId, ti.duration};
        trackLoaded_ = true;
        for (auto* s : meta_) s->onNowPlaying(np);
        covers.request(ti.imageUrl);
        break;
      }
      case ET::PLAY_PAUSE: {
        const bool paused = std::get<bool>(ev->data);
        for (auto* s : meta_) s->onPlaybackState(!paused);
        break;
      }
      case ET::FLUSH:
      case ET::DISC:
      case ET::SEEK:
      case ET::PLAYBACK_START:
        pipe_.requestFlush();
        break;
      case ET::DEPLETED:
        // Context ran out. A "radio" shouldn't go silent: TODO autoplay/station
        // radio via loadTrackFromURI("spotify:station:...") or Web API.
        break;
      default:
        break;
    }
  });

  ctx->session->startTask();
  // TODO: call handler_->notifyAudioReachedPlayback()/notifyAudioEnded() when the
  // sink actually plays a track boundary (needs trackId tagging in the ring) so
  // the phone's progress bar matches what's heard, not what's decoded.
  while (running_) {
    ctx->session->handlePacket();
  }
  {
    std::lock_guard<std::mutex> lk(hmx_);
    handler_.reset();
  }
  // `covers` dies with this frame: make sure no late event can reach it.
  handler->setEventHandler([](std::unique_ptr<cspot::SpircHandler::Event>) {});
  handler->disconnect();
  return true;
}

std::shared_ptr<cspot::SpircHandler> SpotifySession::handler() const {
  std::lock_guard<std::mutex> lk(hmx_);
  return handler_;
}
void SpotifySession::next() {
  if (auto h = handler()) h->nextSong();
}
void SpotifySession::previous() {
  if (auto h = handler()) h->previousSong();
}
void SpotifySession::setPaused(bool paused) {
  // VI-Patch sends "resume" as soon as its hook is ready; don't poke cspot's player
  // before the phone has loaded anything.
  if (!paused && !trackLoaded_) return;
  if (auto h = handler()) h->setPause(paused);
}

}  // namespace sr
