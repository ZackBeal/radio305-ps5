// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 ZackBeal
#include "avtransport.hpp"

#include <cstdio>
#include <utility>
#include <vector>

namespace sr::dlna::avtransport {
namespace {

std::string formatHms(uint32_t totalSec) {
  const unsigned h = totalSec / 3600u;
  const unsigned m = (totalSec % 3600u) / 60u;
  const unsigned s = totalSec % 60u;
  char buf[32];
  std::snprintf(buf, sizeof buf, "%02u:%02u:%02u", h, m, s);
  return std::string(buf);
}

const char* stateName(TransportState state) {
  switch (state) {
    case TransportState::Stopped:
      return "STOPPED";
    case TransportState::Playing:
      return "PLAYING";
    case TransportState::Paused:
      return "PAUSED_PLAYBACK";
  }
  return "STOPPED";
}

}  // namespace

Transport::Transport(Config cfg, Listener* listener)
    : cfg_(std::move(cfg)), listener_(listener) {}

TransportState Transport::state() const { return state_; }

std::string Transport::currentUri() const { return currentUri_; }

std::string Transport::currentMetadata() const { return currentMetadata_; }

Transport::HandleResult Transport::handle(const sr::dlna::soap::Request& req) {
  if (req.id.serviceType != cfg_.serviceType) {
    return {sr::dlna::soap::buildFault(401, "Invalid Action"), true};
  }

  const std::string& action = req.id.action;
  if (action == "SetAVTransportURI") {
    currentUri_ = req.arg("CurrentURI");
    currentMetadata_ = req.arg("CurrentURIMetaData");
    relTimeSec_ = 0;
    if (listener_) listener_->onSetUri(currentUri_, currentMetadata_);
    return {sr::dlna::soap::buildResponse(req.id, {}), false};
  }
  if (action == "Play") {
    state_ = TransportState::Playing;
    if (listener_) listener_->onPlay();
    return {sr::dlna::soap::buildResponse(req.id, {}), false};
  }
  if (action == "Pause") {
    state_ = TransportState::Paused;
    if (listener_) listener_->onPause();
    return {sr::dlna::soap::buildResponse(req.id, {}), false};
  }
  if (action == "Stop") {
    // Keep currentUri_ / currentMetadata_: Stop does not clear the URI.
    state_ = TransportState::Stopped;
    relTimeSec_ = 0;
    if (listener_) listener_->onStop();
    return {sr::dlna::soap::buildResponse(req.id, {}), false};
  }
  if (action == "GetTransportInfo") {
    const std::vector<std::pair<std::string, std::string>> args = {
        {"CurrentTransportState", stateName(state_)},
        {"CurrentTransportStatus", "OK"},
        {"CurrentSpeed", "1"},
    };
    return {sr::dlna::soap::buildResponse(req.id, args), false};
  }
  if (action == "GetPositionInfo") {
    const std::string rel = formatHms(relTimeSec_);
    const std::vector<std::pair<std::string, std::string>> args = {
        {"Track", "1"},
        {"TrackDuration", "00:00:00"},
        {"TrackMetaData", currentMetadata_},
        {"TrackURI", currentUri_},
        {"RelTime", rel},
        {"AbsTime", rel},
        {"RelCount", "0"},
        {"AbsCount", "0"},
    };
    return {sr::dlna::soap::buildResponse(req.id, args), false};
  }
  if (action == "GetMediaInfo") {
    const std::vector<std::pair<std::string, std::string>> args = {
        {"NrTracks", currentUri_.empty() ? "0" : "1"},
        {"MediaDuration", "00:00:00"},
        {"CurrentURI", currentUri_},
        {"CurrentURIMetaData", currentMetadata_},
        {"NextURI", ""},
        {"NextURIMetaData", ""},
        {"PlayMedium", "NETWORK"},
        {"RecordMedium", "NOT_IMPLEMENTED"},
        {"WriteStatus", "NOT_IMPLEMENTED"},
    };
    return {sr::dlna::soap::buildResponse(req.id, args), false};
  }

  return {sr::dlna::soap::buildFault(401, "Invalid Action"), true};
}

}  // namespace sr::dlna::avtransport
