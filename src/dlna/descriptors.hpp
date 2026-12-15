// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 ZackBeal
#pragma once
// Static UPnP MediaRenderer:1 XML descriptors for the DLNA PoC: the device
// description document and the AVTransport / ConnectionManager /
// RenderingControl SCPDs. The service subset is deliberately minimal -- just
// the actions a basic control point needs to set a URI and play/pause it.
#include <string>
#include <string_view>

namespace sr::dlna::descriptors {

// Advertised sink formats, shared by the ConnectionManager SCPD default and
// the GetProtocolInfo answer so the two cannot drift apart.
inline constexpr const char* kSinkProtocolInfo =
    "http-get:*:audio/mpeg:*,http-get:*:audio/mp3:*,http-get:*:audio/wav:*,"
    "http-get:*:audio/x-wav:*,http-get:*:audio/L16;rate=44100;channels=2:*,"
    "http-get:*:audio/L16;rate=48000;channels=2:*,http-get:*:audio/L16:*";

struct DeviceInfo {
  std::string uuid;  // "uuid:..." or a bare UUID -- the prefix is normalised
  std::string friendlyName;
  std::string manufacturer = "Radio 305";
  std::string modelName = "Radio 305";
  std::string modelNumber = "0.1";
};

// "& < > \" '" -> "&amp; &lt; &gt; &quot; &apos;"
std::string xmlEscape(std::string_view s);

std::string deviceDescription(const DeviceInfo& d);  // device XML
std::string avTransportScpd();                       // AVTransport:1 SCPD
std::string connectionManagerScpd();                 // ConnectionManager:1 SCPD
std::string renderingControlScpd();                  // RenderingControl:1 SCPD

}  // namespace sr::dlna::descriptors
