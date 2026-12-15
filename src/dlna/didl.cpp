// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 ZackBeal
#include "didl.hpp"

#include <cstddef>
#include <optional>
#include <string_view>

namespace sr::dlna::didl {
namespace {

bool isSpace(char c) { return c == ' ' || c == '\t' || c == '\r' || c == '\n'; }

bool isNameStart(char c) {
  return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || c == '_';
}

bool isDigit(char c) { return c >= '0' && c <= '9'; }

bool isHexDigit(char c) {
  return isDigit(c) || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F');
}

unsigned hexValue(char c) {
  if (c >= '0' && c <= '9') return static_cast<unsigned>(c - '0');
  if (c >= 'a' && c <= 'f') return static_cast<unsigned>(c - 'a' + 10);
  return static_cast<unsigned>(c - 'A' + 10);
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

void appendUtf8(std::string& out, unsigned long cp) {
  if (cp < 0x80) {
    out += static_cast<char>(cp);
  } else if (cp < 0x800) {
    out += static_cast<char>(0xC0 | (cp >> 6));
    out += static_cast<char>(0x80 | (cp & 0x3F));
  } else if (cp < 0x10000) {
    out += static_cast<char>(0xE0 | (cp >> 12));
    out += static_cast<char>(0x80 | ((cp >> 6) & 0x3F));
    out += static_cast<char>(0x80 | (cp & 0x3F));
  } else {
    out += static_cast<char>(0xF0 | (cp >> 18));
    out += static_cast<char>(0x80 | ((cp >> 12) & 0x3F));
    out += static_cast<char>(0x80 | ((cp >> 6) & 0x3F));
    out += static_cast<char>(0x80 | (cp & 0x3F));
  }
}

bool isValidCodepoint(unsigned long cp) {
  // XML 1.0 chars that can appear as text, minus surrogates and what is
  // beyond the Unicode range. Tab, LF and CR are allowed through.
  return cp == '\t' || cp == '\n' || cp == '\r' ||
         (cp >= 0x20 && cp <= 0xD7FF) || (cp >= 0xE000 && cp <= 0x10FFFF);
}

// Single left-to-right pass, so "&amp;lt;" unescapes to "&lt;", not "<".
// The five named entities are handled like soap.cpp, plus numeric decimal
// (&#NN;) and hexadecimal (&#xHH;) references for valid codepoints.
// Anything else is left as-is.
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
      if (!matched && i + 1 < s.size() && s[i + 1] == '#') {
        size_t j = i + 2;
        bool hex = false;
        if (j < s.size() && (s[j] == 'x' || s[j] == 'X')) {
          hex = true;
          ++j;
        }
        const size_t digitsBegin = j;
        unsigned long cp = 0;
        bool overflow = false;
        while (j < s.size() && (hex ? isHexDigit(s[j]) : isDigit(s[j]))) {
          if (!overflow) {
            cp = cp * (hex ? 16UL : 10UL) +
                 (hex ? hexValue(s[j]) : static_cast<unsigned>(s[j] - '0'));
            if (cp > 0x10FFFFUL) overflow = true;
          }
          ++j;
        }
        if (j > digitsBegin && j < s.size() && s[j] == ';' && !overflow &&
            isValidCodepoint(cp)) {
          appendUtf8(out, cp);
          i = j + 1;
          matched = true;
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
  // Fast reject for a '<' that cannot start a tag name. This also keeps a
  // long run of stray '<' characters from rescanning for '>' each time.
  if (startsWith(s, lt, "</")) {
    if (lt + 2 >= s.size() || !isNameStart(s[lt + 2])) return std::nullopt;
  } else if (!startsWith(s, lt, "<!")) {
    if (lt + 1 >= s.size() || !isNameStart(s[lt + 1])) return std::nullopt;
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

// The value of the named attribute of an opening tag, if it has one.
// Attribute names are matched by local name (the part after any prefix),
// and values may be single-quoted, double-quoted or bare. The value is
// returned raw; callers unescape it.
std::optional<std::string> attributeValue(std::string_view s, const Markup& m,
                                          std::string_view wanted) {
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
    if (localName(name) == wanted) {
      return hasValue ? std::optional<std::string>(std::string(value))
                      : std::optional<std::string>("");
    }
  }
  return std::nullopt;
}

enum class Field { None, Title, Artist, Creator, Album, AlbumArtUri };

Field fieldFor(std::string_view local) {
  if (local == "title") return Field::Title;
  if (local == "artist") return Field::Artist;
  if (local == "creator") return Field::Creator;
  if (local == "album") return Field::Album;
  if (local == "albumArtURI") return Field::AlbumArtUri;
  return Field::None;
}

// True if some "&lt;name" in `s` has the wanted local name.
bool containsEscapedTag(std::string_view s, std::string_view wanted) {
  size_t pos = 0;
  while ((pos = s.find("&lt;", pos)) != std::string_view::npos) {
    const size_t begin = pos + 4;
    if (begin < s.size() && isNameStart(s[begin])) {
      size_t end = begin;
      while (end < s.size() && !isSpace(s[end]) && s[end] != '&' && s[end] != '>' &&
             s[end] != '/' && s[end] != '<') {
        ++end;
      }
      if (localName(s.substr(begin, end - begin)) == wanted) return true;
    }
    pos += 4;
  }
  return false;
}

// True if some unescaped "<name" or "</name" in `s` has the wanted local
// name.
bool containsUnescapedTag(std::string_view s, std::string_view wanted) {
  size_t pos = 0;
  while ((pos = s.find('<', pos)) != std::string_view::npos) {
    size_t begin = pos + 1;
    if (begin < s.size() && s[begin] == '/') ++begin;
    if (begin < s.size() && isNameStart(s[begin]) &&
        localName(tagNameAt(s, begin)) == wanted) {
      return true;
    }
    ++pos;
  }
  return false;
}

// The input looks double-escaped: it starts with an escaped '<', or it
// contains an escaped tag for one of the names we read but no unescaped
// tag of that name (so the escaped form is markup, not text).
bool looksDoubleEscaped(std::string_view s) {
  if (startsWith(trim(s), 0, "&lt;")) return true;
  static constexpr std::string_view kLocals[] = {
      "DIDL-Lite", "title", "artist", "creator", "album", "albumArtURI", "res",
  };
  for (const std::string_view local : kLocals) {
    if (containsEscapedTag(s, local) && !containsUnescapedTag(s, local)) return true;
  }
  return false;
}

// One straight scan over the markup. Field elements contribute their text
// (nested tags ignored, CDATA verbatim), first non-empty value per field
// wins, and upnp:artist beats dc:creator wherever creator appears.
TrackMeta parseInternal(std::string_view s) {
  TrackMeta meta;
  std::string creator;
  bool protocolSeen = false;
  size_t pos = 0;
  // Next '>' at or after the last failure, cached so a long run of stray
  // '<' characters does not rescan the rest of the input for each one.
  size_t nextGt = std::string_view::npos;
  bool nextGtKnown = false;
  while (pos < s.size()) {
    const size_t lt = s.find('<', pos);
    if (lt == std::string_view::npos) break;
    const std::optional<Markup> m = parseMarkup(s, lt);
    if (!m) {
      // A stray '<' (e.g. in text): skip it and keep looking, unless no
      // tag could ever close in what is left.
      if (!nextGtKnown || (nextGt != std::string_view::npos && nextGt < lt)) {
        nextGt = s.find('>', lt);
        nextGtKnown = true;
      }
      if (nextGt == std::string_view::npos) break;
      pos = lt + 1;
      continue;
    }
    if (m->kind != MarkupKind::Opening) {
      pos = m->end;
      continue;
    }
    const std::string_view local = localName(m->name);
    if (local == "res" && !protocolSeen) {
      protocolSeen = true;
      const std::optional<std::string> value = attributeValue(s, *m, "protocolInfo");
      if (value) meta.protocolInfo = std::string(trim(xmlUnescape(*value)));
    }
    const Field field = fieldFor(local);
    if (field == Field::None || m->selfClosing) {
      pos = m->end;
      continue;
    }
    // Collect the element text up to its closing tag. Nested tags are
    // ignored (their text is kept) and CDATA is taken verbatim. An
    // element that never closes is truncated input: it contributes
    // nothing.
    std::string value;
    size_t cur = m->end;
    int depth = 1;
    bool closed = false;
    size_t innerNextGt = std::string_view::npos;
    bool innerNextGtKnown = false;
    while (cur < s.size()) {
      const size_t innerLt = s.find('<', cur);
      if (innerLt == std::string_view::npos) {
        value += xmlUnescape(s.substr(cur));
        cur = s.size();
        break;
      }
      value += xmlUnescape(s.substr(cur, innerLt - cur));
      const std::optional<Markup> inner = parseMarkup(s, innerLt);
      if (!inner) {
        if (!innerNextGtKnown ||
            (innerNextGt != std::string_view::npos && innerNextGt < innerLt)) {
          innerNextGt = s.find('>', innerLt);
          innerNextGtKnown = true;
        }
        if (innerNextGt == std::string_view::npos) {
          cur = s.size();
          break;
        }
        value += '<';  // a stray '<' in the text
        cur = innerLt + 1;
        continue;
      }
      if (inner->kind == MarkupKind::CData) {
        value.append(s.substr(inner->contentBegin, inner->contentEnd - inner->contentBegin));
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
    if (closed) {
      const std::string text(trim(value));
      if (!text.empty()) {
        switch (field) {
          case Field::Title:
            if (meta.title.empty()) meta.title = text;
            break;
          case Field::Artist:
            if (meta.artist.empty()) meta.artist = text;
            break;
          case Field::Creator:
            if (creator.empty()) creator = text;
            break;
          case Field::Album:
            if (meta.album.empty()) meta.album = text;
            break;
          case Field::AlbumArtUri:
            if (meta.albumArtUri.empty()) meta.albumArtUri = text;
            break;
          case Field::None:
            break;
        }
      }
    }
    pos = cur;
  }
  if (meta.artist.empty()) meta.artist = creator;
  return meta;
}

}  // namespace

TrackMeta parse(std::string_view xml) {
  const bool doubled = looksDoubleEscaped(xml);
  if (doubled) {
    TrackMeta unescaped = parseInternal(xmlUnescape(xml));
    if (!unescaped.empty()) return unescaped;
  }
  TrackMeta result = parseInternal(xml);
  if (result.empty() && !doubled && xml.find("&lt;") != std::string_view::npos) {
    TrackMeta unescaped = parseInternal(xmlUnescape(xml));
    if (!unescaped.empty()) return unescaped;
  }
  return result;
}

}  // namespace sr::dlna::didl
