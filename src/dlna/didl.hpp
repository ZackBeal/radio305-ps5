// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 ZackBeal
#pragma once
// Minimal DIDL-Lite metadata parsing for DLNA: pure functions over text, no
// state and no network. The parser is a deliberately simple tag walk, not a
// real XML parser (see didl.cpp, following soap.cpp).
#include <string>
#include <string_view>

namespace sr::dlna::didl {

// The metadata fields we pull out of a DIDL-Lite document.
struct TrackMeta {
  std::string title;         // dc:title
  std::string artist;        // upnp:artist, else dc:creator
  std::string album;         // upnp:album
  std::string albumArtUri;   // upnp:albumArtURI
  std::string protocolInfo;  // protocolInfo attribute on first <res ...>
  bool empty() const {
    return title.empty() && artist.empty() && album.empty() && albumArtUri.empty() &&
           protocolInfo.empty();
  }
};

// Parse a DIDL-Lite document (or a fragment containing its elements).
// Namespace prefixes are matched by local name, so dc:title, a differently
// prefixed title, and a bare unprefixed title all count, as do the unprefixed
// equivalents of the other fields. Attributes on the elements are ignored,
// except protocolInfo on the first <res> element. Extracted text is
// XML-unescaped and trimmed of surrounding ASCII whitespace. An element
// that never closes contributes nothing. Double-escaped input (where the
// markup itself arrives escaped, e.g. starting with "&lt;DIDL-Lite") is
// unescaped once and parsed again. Malformed, truncated or empty input
// yields whatever complete fields were found, possibly none.
TrackMeta parse(std::string_view xml);

}  // namespace sr::dlna::didl
