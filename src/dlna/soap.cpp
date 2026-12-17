// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 ZackBeal
#include "soap.hpp"

#include <cstddef>

namespace sr::dlna::soap {
namespace {

bool isSpace(char c) { return c == ' ' || c == '\t' || c == '\r' || c == '\n'; }

bool isNameStart(char c) {
  return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || c == '_';
}

std::string_view trim(std::string_view s) {
  while (!s.empty() && isSpace(s.front())) s.remove_prefix(1);
  while (!s.empty() && isSpace(s.back())) s.remove_suffix(1);
  return s;
}

bool startsWith(std::string_view s, size_t pos, std::string_view prefix) {
  return pos <= s.size() && prefix.size() <= s.size() - pos &&
         s.compare(pos, prefix.size(), prefix) == 0;
}

// "& < > \" '" -> "&amp; &lt; &gt; &quot; &apos;"
std::string xmlEscape(std::string_view s) {
  std::string out;
  out.reserve(s.size());
  for (const char c : s) {
    switch (c) {
      case '&': out += "&amp;"; break;
      case '<': out += "&lt;"; break;
      case '>': out += "&gt;"; break;
      case '"': out += "&quot;"; break;
      case '\'': out += "&apos;"; break;
      default: out += c; break;
    }
  }
  return out;
}

// Handles the 5 named XML entities only; numeric character references
// (&#...;, &#x...) are not expanded. Call-sites that must handle numeric
// refs should pre-decode via the DIDL helper.
// Single left-to-right pass, so "&amp;lt;" unescapes to "&lt;", not "<".
// Anything that is not one of the five named entities is left as-is.
std::string xmlUnescape(std::string_view s) {
  struct Entity {
    std::string_view text;
    char replacement;
  };
  static constexpr Entity kEntities[] = {
      {"&amp;", '&'}, {"&lt;", '<'}, {"&gt;", '>'}, {"&quot;", '"'}, {"&apos;", '\''},
  };
  std::string out;
  out.reserve(s.size());
  size_t i = 0;
  while (i < s.size()) {
    bool matched = false;
    if (s[i] == '&') {
      for (const Entity& e : kEntities) {
        if (startsWith(s, i, e.text)) {
          out += e.replacement;
          i += e.text.size();
          matched = true;
          break;
        }
      }
    }
    if (!matched) {
      out += s[i];
      ++i;
    }
  }
  return out;
}

// The part of a tag name after the first ':', or the whole name if there is
// no colon.
std::string_view localName(std::string_view tag) {
  const size_t colon = tag.find(':');
  return colon == std::string_view::npos ? tag : tag.substr(colon + 1);
}

// The part of a tag name before the first ':'; empty if there is no colon
// (an unprefixed name is in the default namespace).
std::string_view prefixOf(std::string_view tag) {
  const size_t colon = tag.find(':');
  return colon == std::string_view::npos ? std::string_view{} : tag.substr(0, colon);
}

// True if `name` is the namespace declaration for `prefix`: "xmlns" for the
// default namespace (empty prefix) or "xmlns:<prefix>".
bool isXmlnsFor(std::string_view name, std::string_view prefix) {
  if (prefix.empty()) return name == "xmlns";
  return name.size() == 6 + prefix.size() && startsWith(name, 0, "xmlns:") &&
         name.substr(6) == prefix;
}

// Index of the '>' closing the tag that starts at `from`, ignoring '>'
// inside single- or double-quoted attribute values.
size_t findTagEnd(std::string_view s, size_t from) {
  char quote = '\0';
  for (size_t i = from; i < s.size(); ++i) {
    const char c = s[i];
    if (quote != '\0') {
      if (c == quote) quote = '\0';
    } else if (c == '"' || c == '\'') {
      quote = c;
    } else if (c == '>') {
      return i;
    }
  }
  return std::string_view::npos;
}

// A tag name starting at `pos`: runs until whitespace, '/' or '>'.
std::string_view tagNameAt(std::string_view s, size_t pos) {
  size_t i = pos;
  while (i < s.size() && !isSpace(s[i]) && s[i] != '>' && s[i] != '/') ++i;
  return pos <= s.size() ? s.substr(pos, i - pos) : std::string_view{};
}

enum class MarkupKind { Opening, Closing, Comment, CData, Pi, Declaration };

// One piece of markup starting at a '<'. `end` is one past its last byte;
// for a tag, `gt` is the index of its '>'.
struct Markup {
  MarkupKind kind = MarkupKind::Opening;
  std::string_view name;  // tag name, for Opening/Closing
  size_t lt = std::string_view::npos;
  size_t gt = std::string_view::npos;
  size_t end = std::string_view::npos;
  size_t contentBegin = 0;  // CData only
  size_t contentEnd = 0;    // CData only
  bool selfClosing = false;  // Opening only: "<x/>"
};

std::optional<Markup> parseMarkup(std::string_view s, size_t lt) {
  Markup m;
  m.lt = lt;
  if (startsWith(s, lt, "<!--")) {
    const size_t close = s.find("-->", lt + 4);
    if (close == std::string_view::npos) return std::nullopt;
    m.kind = MarkupKind::Comment;
    m.end = close + 3;
    return m;
  }
  if (startsWith(s, lt, "<![CDATA[")) {
    const size_t close = s.find("]]>", lt + 9);
    if (close == std::string_view::npos) return std::nullopt;
    m.kind = MarkupKind::CData;
    m.contentBegin = lt + 9;
    m.contentEnd = close;
    m.end = close + 3;
    return m;
  }
  if (startsWith(s, lt, "<?")) {
    const size_t close = s.find("?>", lt + 2);
    if (close == std::string_view::npos) return std::nullopt;
    m.kind = MarkupKind::Pi;
    m.end = close + 2;
    return m;
  }
  const size_t gt = findTagEnd(s, lt);
  if (gt == std::string_view::npos) return std::nullopt;
  m.gt = gt;
  m.end = gt + 1;
  if (startsWith(s, lt, "</")) {
    m.kind = MarkupKind::Closing;
    m.name = tagNameAt(s, lt + 2);
    if (m.name.empty() || !isNameStart(m.name.front())) return std::nullopt;
    return m;
  }
  if (startsWith(s, lt, "<!")) {
    m.kind = MarkupKind::Declaration;
    return m;
  }
  m.kind = MarkupKind::Opening;
  m.name = tagNameAt(s, lt + 1);
  if (m.name.empty() || !isNameStart(m.name.front())) return std::nullopt;
  size_t last = gt;
  while (last > lt && isSpace(s[last - 1])) --last;
  m.selfClosing = last > lt && s[last - 1] == '/';
  return m;
}

// The value of the namespace declaration for `prefix` on an opening tag: the
// "xmlns:<prefix>" attribute, or "xmlns" when `prefix` is empty. With no
// `prefix` it falls back to the first xmlns* attribute of any kind (the old
// heuristic). Attribute values are read raw (quoted or bare); the namespace
// URNs we care about contain no entities.
std::optional<std::string> xmlnsValue(std::string_view s, const Markup& m,
                                      std::optional<std::string_view> prefix) {
  const size_t begin = m.lt + 1 + m.name.size();
  if (begin > m.gt) return std::nullopt;
  const std::string_view attrs = s.substr(begin, m.gt - begin);
  size_t i = 0;
  while (i < attrs.size()) {
    while (i < attrs.size() && (isSpace(attrs[i]) || attrs[i] == '/')) ++i;
    if (i >= attrs.size()) break;
    const size_t nameBegin = i;
    while (i < attrs.size() && !isSpace(attrs[i]) && attrs[i] != '=' && attrs[i] != '/') ++i;
    const std::string_view name = attrs.substr(nameBegin, i - nameBegin);
    if (name.empty()) {
      ++i;
      continue;
    }
    while (i < attrs.size() && isSpace(attrs[i])) ++i;
    std::string_view value;
    bool hasValue = false;
    if (i < attrs.size() && attrs[i] == '=') {
      ++i;
      while (i < attrs.size() && isSpace(attrs[i])) ++i;
      if (i < attrs.size() && (attrs[i] == '"' || attrs[i] == '\'')) {
        const char quote = attrs[i++];
        const size_t valueBegin = i;
        while (i < attrs.size() && attrs[i] != quote) ++i;
        if (i >= attrs.size()) return std::nullopt;
        value = attrs.substr(valueBegin, i - valueBegin);
        ++i;
      } else {
        const size_t valueBegin = i;
        while (i < attrs.size() && !isSpace(attrs[i])) ++i;
        value = attrs.substr(valueBegin, i - valueBegin);
      }
      hasValue = true;
    }
    const bool match = prefix ? isXmlnsFor(name, *prefix)
                              : (name == "xmlns" || startsWith(name, 0, "xmlns:"));
    if (match) {
      return hasValue ? std::optional<std::string>(std::string(value)) : std::optional<std::string>("");
    }
  }
  return std::nullopt;
}

bool skippable(const Markup& m) {
  return m.kind == MarkupKind::Comment || m.kind == MarkupKind::CData ||
         m.kind == MarkupKind::Pi || m.kind == MarkupKind::Declaration;
}

}  // namespace

std::optional<ActionId> parseSoapAction(std::string_view header) {
  std::string_view s = trim(header);
  if (s.size() >= 2 && s.front() == '"' && s.back() == '"') s = s.substr(1, s.size() - 2);
  s = trim(s);
  const size_t hash = s.rfind('#');
  if (hash == std::string_view::npos) return std::nullopt;
  const std::string_view serviceType = trim(s.substr(0, hash));
  const std::string_view action = trim(s.substr(hash + 1));
  if (serviceType.empty() || action.empty()) return std::nullopt;
  return ActionId{std::string(serviceType), std::string(action)};
}

std::string Request::arg(std::string_view name) const {
  for (const auto& a : args) {
    if (a.first == name) return a.second;
  }
  return "";
}

std::optional<Request> parseEnvelope(std::string_view body) {
  // Find the opening Body tag (any prefix). Comments, CDATA sections and
  // processing instructions before it are skipped as whole markup.
  size_t pos = 0;
  size_t afterBody = std::string_view::npos;
  std::optional<Markup> bodyTag;
  std::optional<Markup> envelopeTag;
  while (pos < body.size()) {
    const size_t lt = body.find('<', pos);
    if (lt == std::string_view::npos) return std::nullopt;
    const std::optional<Markup> m = parseMarkup(body, lt);
    if (!m) return std::nullopt;
    if (m->kind == MarkupKind::Opening && localName(m->name) == "Envelope" && !envelopeTag) {
      envelopeTag = *m;
    }
    if (m->kind == MarkupKind::Opening && localName(m->name) == "Body") {
      if (m->selfClosing) return std::nullopt;
      bodyTag = *m;
      afterBody = m->end;
      break;
    }
    if (m->kind == MarkupKind::Closing && localName(m->name) == "Body") return std::nullopt;
    pos = m->end;
  }
  if (afterBody == std::string_view::npos) return std::nullopt;

  // The first tag inside Body that is not a comment/CDATA/PI is the action.
  pos = afterBody;
  std::optional<Markup> action;
  while (pos < body.size()) {
    const size_t lt = body.find('<', pos);
    if (lt == std::string_view::npos) return std::nullopt;
    const std::optional<Markup> m = parseMarkup(body, lt);
    if (!m) return std::nullopt;
    if (skippable(*m)) {
      pos = m->end;
      continue;
    }
    if (m->kind == MarkupKind::Closing) return std::nullopt;
    action = *m;
    break;
  }
  if (!action) return std::nullopt;

  // Resolve the action element's prefix to its namespace binding: on the
  // action itself first, then inherited from Body and Envelope. Only if none
  // is declared do we fall back to the first xmlns* attribute (old
  // heuristic).
  const std::string_view actionPrefix = prefixOf(action->name);
  std::optional<std::string> serviceType = xmlnsValue(body, *action, actionPrefix);
  if (!serviceType && bodyTag) serviceType = xmlnsValue(body, *bodyTag, actionPrefix);
  if (!serviceType && envelopeTag) serviceType = xmlnsValue(body, *envelopeTag, actionPrefix);
  if (!serviceType) serviceType = xmlnsValue(body, *action, std::nullopt);
  if (!serviceType || serviceType->empty()) return std::nullopt;
  const std::string_view actionName = localName(action->name);
  if (actionName.empty()) return std::nullopt;

  Request req;
  req.id = ActionId{*serviceType, std::string(actionName)};
  if (action->selfClosing) return req;

  // Walk the child elements of the action element. A child's value is its
  // text with nested tags ignored (the tags, not their text) and CDATA
  // taken verbatim; surrounding whitespace is trimmed and the five named
  // entities are unescaped in ordinary text.
  pos = action->end;
  while (true) {
    const size_t lt = body.find('<', pos);
    if (lt == std::string_view::npos) return std::nullopt;
    const std::optional<Markup> m = parseMarkup(body, lt);
    if (!m) return std::nullopt;
    if (skippable(*m)) {
      pos = m->end;
      continue;
    }
    if (m->kind == MarkupKind::Closing) {
      if (m->name == action->name) break;
      pos = m->end;  // stray closing tag: ignore it
      continue;
    }
    if (m->selfClosing) {
      req.args.emplace_back(std::string(m->name), std::string());
      pos = m->end;
      continue;
    }
    std::string value;
    size_t cur = m->end;
    int depth = 1;
    bool closed = false;
    while (cur < body.size()) {
      const size_t innerLt = body.find('<', cur);
      if (innerLt == std::string_view::npos) return std::nullopt;
      value += xmlUnescape(body.substr(cur, innerLt - cur));
      const std::optional<Markup> inner = parseMarkup(body, innerLt);
      if (!inner) return std::nullopt;
      if (inner->kind == MarkupKind::CData) {
        value.append(body.substr(inner->contentBegin, inner->contentEnd - inner->contentBegin));
        cur = inner->end;
        continue;
      }
      if (inner->kind == MarkupKind::Comment || inner->kind == MarkupKind::Pi ||
          inner->kind == MarkupKind::Declaration) {
        cur = inner->end;
        continue;
      }
      if (inner->kind == MarkupKind::Closing) {
        --depth;
        cur = inner->end;
        if (depth == 0) {
          closed = true;
          break;
        }
        continue;
      }
      if (!inner->selfClosing) ++depth;
      cur = inner->end;
    }
    if (!closed) return std::nullopt;
    req.args.emplace_back(std::string(m->name), std::string(trim(value)));
    pos = cur;
  }
  return req;
}

std::string buildResponse(const ActionId& id,
                          const std::vector<std::pair<std::string, std::string>>& args) {
  std::string out =
      "<?xml version=\"1.0\" encoding=\"utf-8\"?>\n"
      "<s:Envelope xmlns:s=\"http://schemas.xmlsoap.org/soap/envelope/\"\n"
      "            s:encodingStyle=\"http://schemas.xmlsoap.org/soap/encoding/\">\n"
      "  <s:Body>\n";
  out += "    <u:" + id.action + "Response xmlns:u=\"" + xmlEscape(id.serviceType) + "\">\n";
  for (const auto& a : args) {
    out += "      <" + a.first + ">" + xmlEscape(a.second) + "</" + a.first + ">\n";
  }
  out += "    </u:" + id.action + "Response>\n"
         "  </s:Body>\n"
         "</s:Envelope>\n";
  return out;
}

std::string buildFault(int errorCode, std::string_view errorDescription) {
  std::string out =
      "<?xml version=\"1.0\" encoding=\"utf-8\"?>\n"
      "<s:Envelope xmlns:s=\"http://schemas.xmlsoap.org/soap/envelope/\"\n"
      "            s:encodingStyle=\"http://schemas.xmlsoap.org/soap/encoding/\">\n"
      "  <s:Body>\n"
      "    <s:Fault>\n"
      "      <faultcode>s:Client</faultcode>\n"
      "      <faultstring>UPnPError</faultstring>\n"
      "      <detail>\n"
      "        <UPnPError xmlns=\"urn:schemas-upnp-org:control-1-0\">\n";
  out += "          <errorCode>" + std::to_string(errorCode) + "</errorCode>\n";
  out += "          <errorDescription>" + xmlEscape(errorDescription) + "</errorDescription>\n";
  out +=
      "        </UPnPError>\n"
      "      </detail>\n"
      "    </s:Fault>\n"
      "  </s:Body>\n"
      "</s:Envelope>\n";
  return out;
}

}  // namespace sr::dlna::soap
