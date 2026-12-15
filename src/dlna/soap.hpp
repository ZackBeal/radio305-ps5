// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 ZackBeal
#pragma once
// Minimal SOAP action parsing and response building for the DLNA PoC: pure
// functions over text, no state and no network. The parser is a deliberately
// simple tag walk, not a real XML parser (see soap.cpp).
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace sr::dlna::soap {

// Parsed SOAPAction header value, e.g. from
//   "urn:schemas-upnp-org:service:AVTransport:1#SetAVTransportURI"
struct ActionId {
  std::string serviceType;  // "urn:schemas-upnp-org:service:AVTransport:1"
  std::string action;       // "SetAVTransportURI"
};

// Parse a SOAPAction header value. Accept optional surrounding quotes.
// Returns nullopt on malformed input.
std::optional<ActionId> parseSoapAction(std::string_view header);

// Parsed SOAP request body. Keeps arguments as a flat key->value list
// (we only need to read, not round-trip). Keys are the raw element names.
struct Request {
  ActionId id;
  std::vector<std::pair<std::string, std::string>> args;
  std::string arg(std::string_view name) const;  // first match or "".
};

// Parse a full SOAP envelope body. The input is the raw request body bytes.
// Returns nullopt if the envelope doesn't parse or there's no u:ActionName
// element inside Body.
std::optional<Request> parseEnvelope(std::string_view body);

// Build a SOAP response envelope. `args` is the list of out-arguments
// to include inside the <u:ActionNameResponse> element.
std::string buildResponse(const ActionId& id,
                          const std::vector<std::pair<std::string, std::string>>& args);

// Build a SOAP fault for an unknown/failing action.
// errorCode 401 "Invalid Action", 402 "Invalid Args", 501 "Action Failed".
std::string buildFault(int errorCode, std::string_view errorDescription);

}  // namespace sr::dlna::soap
