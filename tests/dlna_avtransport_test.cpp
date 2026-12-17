// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 ZackBeal
// dlna::avtransport: AVTransport state machine over parsed SOAP requests.
#include <cstdio>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "dlna/avtransport.hpp"
#include "dlna/soap.hpp"

static int g_fail = 0;
#define CHECK(c) \
  do { if (!(c)) { std::fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); ++g_fail; } } while (0)

static bool has(const std::string& s, const std::string& needle) {
  return s.find(needle) != std::string::npos;
}

static const char* kService = "urn:schemas-upnp-org:service:AVTransport:1";

using sr::dlna::avtransport::Transport;
using sr::dlna::avtransport::TransportState;

static sr::dlna::soap::Request makeReq(
    const std::string& action,
    std::vector<std::pair<std::string, std::string>> args = {},
    const std::string& serviceType = kService) {
  sr::dlna::soap::Request req;
  req.id = sr::dlna::soap::ActionId{serviceType, action};
  req.args = std::move(args);
  return req;
}

struct RecordingListener : sr::dlna::avtransport::Listener {
  int setUriCalls = 0;
  std::string uri;
  std::string metadata;
  int playCalls = 0;
  int pauseCalls = 0;
  int stopCalls = 0;

  void onSetUri(std::string_view u, std::string_view m) override {
    ++setUriCalls;
    uri = std::string(u);
    metadata = std::string(m);
  }
  void onPlay() override { ++playCalls; }
  void onPause() override { ++pauseCalls; }
  void onStop() override { ++stopCalls; }
};

int main() {
  RecordingListener listener;
  Transport transport(sr::dlna::avtransport::Config{}, &listener);

  // After construction: stopped, no URI.
  CHECK(transport.state() == TransportState::Stopped);
  CHECK(transport.currentUri().empty());
  CHECK(transport.currentMetadata().empty());

  // SetAVTransportURI stores the URI/metadata, notifies, leaves state alone.
  const auto setUri = transport.handle(makeReq(
      "SetAVTransportURI",
      {{"CurrentURI", "http://x/track.wav"}, {"CurrentURIMetaData", "meta"}}));
  CHECK(!setUri.fault);
  CHECK(has(setUri.envelope, "SetAVTransportURIResponse"));
  CHECK(transport.state() == TransportState::Stopped);
  CHECK(transport.currentUri() == "http://x/track.wav");
  CHECK(transport.currentMetadata() == "meta");
  CHECK(listener.setUriCalls == 1);
  CHECK(listener.uri == "http://x/track.wav");
  CHECK(listener.metadata == "meta");

  // Play / Pause / Stop drive the state and notify the listener once each.
  const auto play = transport.handle(makeReq("Play"));
  CHECK(!play.fault);
  CHECK(has(play.envelope, "PlayResponse"));
  CHECK(transport.state() == TransportState::Playing);
  CHECK(listener.playCalls == 1);

  // GetTransportInfo in Playing state reports PLAYING.
  const auto transportInfo = transport.handle(makeReq("GetTransportInfo"));
  CHECK(!transportInfo.fault);
  CHECK(has(transportInfo.envelope, "<CurrentTransportState>PLAYING</CurrentTransportState>"));
  CHECK(has(transportInfo.envelope, "<CurrentTransportStatus>OK</CurrentTransportStatus>"));
  CHECK(has(transportInfo.envelope, "<CurrentSpeed>1</CurrentSpeed>"));

  // GetPositionInfo reports the stored URI/metadata.
  const auto positionInfo = transport.handle(makeReq("GetPositionInfo"));
  CHECK(!positionInfo.fault);
  CHECK(has(positionInfo.envelope, "<TrackURI>http://x/track.wav</TrackURI>"));
  CHECK(has(positionInfo.envelope, "<TrackMetaData>meta</TrackMetaData>"));
  CHECK(has(positionInfo.envelope, "<Track>1</Track>"));

  // GetMediaInfo reports one track while a URI is set.
  const auto mediaInfo = transport.handle(makeReq("GetMediaInfo"));
  CHECK(!mediaInfo.fault);
  CHECK(has(mediaInfo.envelope, "<NrTracks>1</NrTracks>"));
  CHECK(has(mediaInfo.envelope, "<CurrentURI>http://x/track.wav</CurrentURI>"));
  CHECK(has(mediaInfo.envelope, "<PlayMedium>NETWORK</PlayMedium>"));

  const auto pause = transport.handle(makeReq("Pause"));
  CHECK(!pause.fault);
  CHECK(transport.state() == TransportState::Paused);
  CHECK(listener.pauseCalls == 1);
  const auto pausedInfo = transport.handle(makeReq("GetTransportInfo"));
  CHECK(has(pausedInfo.envelope, "<CurrentTransportState>PAUSED_PLAYBACK</CurrentTransportState>"));

  const auto stop = transport.handle(makeReq("Stop"));
  CHECK(!stop.fault);
  CHECK(transport.state() == TransportState::Stopped);
  CHECK(listener.stopCalls == 1);
  // Stop does not clear the current URI.
  CHECK(transport.currentUri() == "http://x/track.wav");
  CHECK(transport.currentMetadata() == "meta");

  // Unknown action -> fault 401.
  const auto unknown = transport.handle(makeReq("Seek"));
  CHECK(unknown.fault);
  CHECK(has(unknown.envelope, "errorCode>401"));

  // Mismatched serviceType -> fault 401, and no listener notification.
  const auto mismatched = transport.handle(makeReq(
      "Play", {}, "urn:schemas-upnp-org:service:ConnectionManager:1"));
  CHECK(mismatched.fault);
  CHECK(has(mismatched.envelope, "errorCode>401"));
  CHECK(transport.state() == TransportState::Stopped);
  CHECK(listener.playCalls == 1);

  // A transport without a listener (and a fresh one) handles requests too.
  Transport bare(sr::dlna::avtransport::Config{});
  const auto barePlay = bare.handle(makeReq("Play"));
  CHECK(!barePlay.fault);
  CHECK(bare.state() == TransportState::Playing);
  const auto bareMedia = bare.handle(makeReq("GetMediaInfo"));
  CHECK(has(bareMedia.envelope, "<NrTracks>0</NrTracks>"));

  // Re-entrancy: a listener may call back into Transport, exactly as
  // dlna_source's onSetUri does (transport().setState / setRelTimeSeconds).
  // Listener callbacks must run with the internal mutex released; with a
  // non-recursive std::mutex this test deadlocks if that ever regresses.
  {
    struct ReentrantListener : sr::dlna::avtransport::Listener {
      Transport* t = nullptr;
      int setUriCalls = 0;
      int playCalls = 0;
      bool sawNewUri = false;
      void onSetUri(std::string_view uri, std::string_view) override {
        ++setUriCalls;
        t->setState(TransportState::Stopped);
        t->setRelTimeSeconds(0);
        sawNewUri = t->currentUri() == std::string(uri);
      }
      void onPlay() override {
        ++playCalls;
        // The track ends immediately: the player pushes the state on.
        t->setState(TransportState::Paused);
        t->setRelTimeSeconds(3);
      }
    };
    ReentrantListener reentrant;
    Transport t(sr::dlna::avtransport::Config{}, &reentrant);
    reentrant.t = &t;

    const auto reentrantUri = t.handle(makeReq(
        "SetAVTransportURI", {{"CurrentURI", "http://x/r.wav"}, {"CurrentURIMetaData", ""}}));
    CHECK(!reentrantUri.fault);
    CHECK(reentrant.setUriCalls == 1);
    CHECK(reentrant.sawNewUri);
    CHECK(t.state() == TransportState::Stopped);

    const auto reentrantPlay = t.handle(makeReq("Play"));
    CHECK(!reentrantPlay.fault);
    CHECK(reentrant.playCalls == 1);
    // The listener's write landed after handle() recorded Playing.
    CHECK(t.state() == TransportState::Paused);
    CHECK(has(t.handle(makeReq("GetPositionInfo")).envelope,
              "<RelTime>00:00:03</RelTime>"));
  }

  std::printf("%s (%d failure(s))\n", g_fail ? "FAILED" : "ok", g_fail);
  return g_fail ? 1 : 0;
}
