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
    case TransportState::NoMediaPresent:
      return "NO_MEDIA_PRESENT";
  }
  return "STOPPED";
}

}  // namespace

Transport::Transport(Config cfg, Listener* listener)
    : cfg_(std::move(cfg)), listener_(listener) {}

TransportState Transport::state() const {
  std::lock_guard<std::mutex> lk(mu_);
  return state_;
}

std::string Transport::currentUri() const {
  std::lock_guard<std::mutex> lk(mu_);
  return currentUri_;
}

std::string Transport::currentMetadata() const {
  std::lock_guard<std::mutex> lk(mu_);
  return currentMetadata_;
}

void Transport::setState(TransportState s) {
  std::lock_guard<std::mutex> lk(mu_);
  state_ = s;
}

void Transport::setRelTimeSeconds(uint32_t sec) {
  std::lock_guard<std::mutex> lk(mu_);
  relTimeSec_ = sec;
}

Transport::HandleResult Transport::handle(const sr::dlna::soap::Request& req) {
  if (req.id.serviceType != cfg_.serviceType) {
    return {sr::dlna::soap::buildFault(401, "Invalid Action"), true};
  }

  // The state transition and the response are built under the lock; the
  // listener callback is remembered here and fired after the lock is released
  // so a listener that calls back into Transport cannot deadlock.
  enum class Pending { None, SetUri, Play, Pause, Stop };
  // Unknown actions - and an out-of-range state_ pushed in via setState(),
  // which makes the switches below fall through - keep the pre-lock 401 fault.
  HandleResult out{sr::dlna::soap::buildFault(401, "Invalid Action"), true};
  Pending pending = Pending::None;
  std::string cbUri;
  std::string cbMetadata;
  {
    std::lock_guard<std::mutex> lk(mu_);
    const std::string& action = req.id.action;
    if (action == "SetAVTransportURI") {
      currentUri_ = req.arg("CurrentURI");
      currentMetadata_ = req.arg("CurrentURIMetaData");
      state_ = TransportState::Stopped;
      relTimeSec_ = 0;
      cbUri = currentUri_;
      cbMetadata = currentMetadata_;
      pending = Pending::SetUri;
      out = {sr::dlna::soap::buildResponse(req.id, {}), false};
    } else if (action == "Play") {
      switch (state_) {
        case TransportState::NoMediaPresent:
          out = {sr::dlna::soap::buildFault(701, "Transition not available"), true};
          break;
        case TransportState::Playing:
          out = {sr::dlna::soap::buildResponse(req.id, {}), false};
          break;
        case TransportState::Stopped:
        case TransportState::Paused:
          state_ = TransportState::Playing;
          pending = Pending::Play;
          out = {sr::dlna::soap::buildResponse(req.id, {}), false};
          break;
      }
    } else if (action == "Pause") {
      switch (state_) {
        case TransportState::NoMediaPresent:
        case TransportState::Stopped:
          out = {sr::dlna::soap::buildFault(701, "Transition not available"), true};
          break;
        case TransportState::Paused:
          out = {sr::dlna::soap::buildResponse(req.id, {}), false};
          break;
        case TransportState::Playing:
          state_ = TransportState::Paused;
          pending = Pending::Pause;
          out = {sr::dlna::soap::buildResponse(req.id, {}), false};
          break;
      }
    } else if (action == "Stop") {
      switch (state_) {
        case TransportState::NoMediaPresent:
          out = {sr::dlna::soap::buildFault(701, "Transition not available"), true};
          break;
        case TransportState::Stopped:
          out = {sr::dlna::soap::buildResponse(req.id, {}), false};
          break;
        case TransportState::Playing:
        case TransportState::Paused:
          // Keep currentUri_ / currentMetadata_: Stop does not clear the URI.
          state_ = TransportState::Stopped;
          relTimeSec_ = 0;
          pending = Pending::Stop;
          out = {sr::dlna::soap::buildResponse(req.id, {}), false};
          break;
      }
    } else if (action == "GetTransportInfo") {
      const std::vector<std::pair<std::string, std::string>> args = {
          {"CurrentTransportState", stateName(state_)},
          {"CurrentTransportStatus", "OK"},
          {"CurrentSpeed", "1"},
      };
      out = {sr::dlna::soap::buildResponse(req.id, args), false};
    } else if (action == "GetPositionInfo") {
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
      out = {sr::dlna::soap::buildResponse(req.id, args), false};
    } else if (action == "GetMediaInfo") {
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
      out = {sr::dlna::soap::buildResponse(req.id, args), false};
    }
  }

  // Lock released: safe for the listener to call back into Transport.
  if (listener_ != nullptr) {
    switch (pending) {
      case Pending::None:
        break;
      case Pending::SetUri:
        listener_->onSetUri(cbUri, cbMetadata);
        break;
      case Pending::Play:
        listener_->onPlay();
        break;
      case Pending::Pause:
        listener_->onPause();
        break;
      case Pending::Stop:
        listener_->onStop();
        break;
    }
  }
  return out;
}

}  // namespace sr::dlna::avtransport
