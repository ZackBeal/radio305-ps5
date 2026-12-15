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
