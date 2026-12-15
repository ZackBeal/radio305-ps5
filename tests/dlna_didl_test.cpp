// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 ZackBeal
// dlna::didl: DIDL-Lite metadata parsing.
#include <cstdio>
#include <string>

#include "dlna/didl.hpp"

using namespace sr::dlna::didl;
static int g_fail = 0;
#define CHECK(c) \
  do { if (!(c)) { std::fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); ++g_fail; } } while (0)

int main() {
  // Standard DIDL-Lite (BubbleUPnP style) with all fields present.
  const TrackMeta std1 = parse(
      "<?xml version=\"1.0\" encoding=\"utf-8\"?>\n"
      "<DIDL-Lite xmlns=\"urn:schemas-upnp-org:metadata-1-0/DIDL-Lite/\"\n"
      "           xmlns:dc=\"http://purl.org/dc/elements/1.1/\"\n"
      "           xmlns:upnp=\"urn:schemas-upnp-org:metadata-1-0/upnp/\"\n"
      "           xmlns:dlna=\"urn:schemas-dlna-org:metadata-1-0/\"          >\n"
      "  <item id=\"123\" parentID=\"0\" restricted=\"1\">\n"
      "    <res protocolInfo=\"http-get:*:audio/mpeg:DLNA.ORG_OP=01;DLNA.ORG_CI=0;DLNA.ORG_FLAGS=01700000000000000000000000000000\">http://x.y/song.mp3</res>\n"
      "    <dc:title>Blue in Green</dc:title>\n"
      "    <upnp:class>object.item.audioItem.musicTrack</upnp:class>\n"
      "    <dc:creator>Miles Davis</dc:creator>\n"
      "    <upnp:artist>Miles Davis</upnp:artist>\n"
      "    <upnp:album>Kind of Blue</upnp:album>\n"
      "    <upnp:albumArtURI dlna:profileID=\"JPEG_TN\">http://x.y/cover.jpg</upnp:albumArtURI>\n"
      "  </item>\n"
      "</DIDL-Lite>\n");
  CHECK(!std1.empty());
  CHECK(std1.title == "Blue in Green");
  CHECK(std1.artist == "Miles Davis");
  CHECK(std1.album == "Kind of Blue");
  CHECK(std1.albumArtUri == "http://x.y/cover.jpg");
  CHECK(std1.protocolInfo ==
        "http-get:*:audio/mpeg:DLNA.ORG_OP=01;DLNA.ORG_CI=0;DLNA.ORG_FLAGS=01700000000000000000000000000000");

  // dc:creator fallback when upnp:artist is absent (Plex style).
  const TrackMeta creatorOnly = parse(
      "<DIDL-Lite><item>"
      "<dc:title>Song</dc:title>"
      "<dc:creator>The Creator</dc:creator>"
      "<upnp:album>Alb</upnp:album>"
      "</item></DIDL-Lite>");
  CHECK(creatorOnly.title == "Song");
  CHECK(creatorOnly.artist == "The Creator");

  // upnp:artist beats dc:creator even when dc:creator comes first.
  const TrackMeta artistWins = parse(
      "<item><dc:creator>Creator First</dc:creator>"
      "<upnp:artist>Artist Second</upnp:artist></item>");
  CHECK(artistWins.artist == "Artist Second");

  // An empty upnp:artist element does not block the dc:creator fallback.
  const TrackMeta emptyArtist = parse(
      "<item><upnp:artist></upnp:artist>"
      "<dc:creator>Fallback</dc:creator></item>");
  CHECK(emptyArtist.artist == "Fallback");

  // Attributes on field tags are ignored, even with '>' inside quotes.
  const TrackMeta attrs = parse(
      "<item>"
      "<upnp:artist role=\"AlbumArtist\">Album Singer</upnp:artist>"
      "<dc:title id='t1'>Titled</dc:title>"
      "<upnp:album xmlns:upnp=\"urn:x\" data-note=\"a > b\">Attrs Alb</upnp:album>"
      "</item>");
  CHECK(attrs.artist == "Album Singer");
  CHECK(attrs.title == "Titled");
  CHECK(attrs.album == "Attrs Alb");

  // Unprefixed equivalents (VLC / MiniDLNA style leniency).
  const TrackMeta plain = parse(
      "<DIDL-Lite><item>"
      "<res protocolInfo=\"http-get:*:audio/ogg:*\"/>"
      "<title>Plain Title</title>"
      "<creator>Plain Creator</creator>"
      "<album>Plain Album</album>"
      "<albumArtURI>http://x.y/plain.jpg</albumArtURI>"
      "</item></DIDL-Lite>");
  CHECK(plain.title == "Plain Title");
  CHECK(plain.artist == "Plain Creator");
  CHECK(plain.album == "Plain Album");
  CHECK(plain.albumArtUri == "http://x.y/plain.jpg");
  CHECK(plain.protocolInfo == "http-get:*:audio/ogg:*");

  // Differently prefixed names match by local name too.
  const TrackMeta oddPrefix = parse(
      "<DIDL-Lite><item>"
      "<d:title>Odd Title</d:title>"
      "<u:artist>Odd Artist</u:artist>"
      "</item></DIDL-Lite>");
  CHECK(oddPrefix.title == "Odd Title");
  CHECK(oddPrefix.artist == "Odd Artist");

  // Entity unescaping in text, including &amp; in the albumArtURI URL.
  const TrackMeta esc = parse(
      "<item>"
      "<dc:title>Tom &amp; Jerry &lt;3 &gt; &quot;Q&quot; &apos;A&apos;</dc:title>"
      "<upnp:artist>Fish &amp; Chips</upnp:artist>"
      "<upnp:album>1 &lt; 2 &amp; 3 &gt; 2</upnp:album>"
      "<upnp:albumArtURI>http://x.y/c.jpg?a=1&amp;b=2&amp;c=3</upnp:albumArtURI>"
      "</item>");
  CHECK(esc.title == "Tom & Jerry <3 > \"Q\" 'A'");
  CHECK(esc.artist == "Fish & Chips");
  CHECK(esc.album == "1 < 2 & 3 > 2");
  CHECK(esc.albumArtUri == "http://x.y/c.jpg?a=1&b=2&c=3");

  // Numeric entities: decimal, hex, multi-byte UTF-8, and for '&' itself.
  const TrackMeta numeric = parse(
      "<item><dc:title>&#84;&#x6f;m &#233; &#xE9; &#8364; &#x1F600; &#38;&#x26;</dc:title></item>");
  CHECK(numeric.title == "Tom \xC3\xA9 \xC3\xA9 \xE2\x82\xAC \xF0\x9F\x98\x80 &&");

  // Invalid numeric references and unknown entities are left as-is.
  const TrackMeta invalid = parse(
      "<item><dc:title>Bad &#xD800; &#9999999999; &#xZZ; &#; &unknown; &amp</dc:title></item>");
  CHECK(invalid.title == "Bad &#xD800; &#9999999999; &#xZZ; &#; &unknown; &amp");

  // Unescaping is a single pass: "&amp;lt;" becomes "&lt;", not "<".
  const TrackMeta singlePass = parse("<item><dc:title>a &amp;lt; b</dc:title></item>");
  CHECK(singlePass.title == "a &lt; b");

  // Surrounding whitespace is trimmed; inner whitespace is kept.
  const TrackMeta padded = parse(
      "<item>\n  <dc:title>\n\t  Padded  Title \r\n  </dc:title>\n"
      "  <upnp:artist>  Spaced Artist  </upnp:artist>\n</item>");
  CHECK(padded.title == "Padded  Title");
  CHECK(padded.artist == "Spaced Artist");

  // CDATA content is taken verbatim.
  const TrackMeta cdata = parse(
      "<item><dc:title><![CDATA[A & B <live>]]></dc:title></item>");
  CHECK(cdata.title == "A & B <live>");

  // First non-empty value per field wins.
  const TrackMeta firstWins = parse(
      "<item><dc:title></dc:title><dc:title/>"
      "<dc:title>Second Title</dc:title><dc:title>Third Title</dc:title>"
      "<upnp:album>First Alb</upnp:album><upnp:album>Second Alb</upnp:album></item>");
  CHECK(firstWins.title == "Second Title");
  CHECK(firstWins.album == "First Alb");

  // <res protocolInfo>: single quotes, other attributes around it, spaces
  // around '=', self-closing tag, and entities in the value.
  const TrackMeta res1 = parse(
      "<item><res size=\"42\" protocolInfo='http-get:*:audio/flac:*' duration=\"0:03:00\">http://x.y/f</res></item>");
  CHECK(res1.protocolInfo == "http-get:*:audio/flac:*");
  const TrackMeta res2 = parse("<item><res protocolInfo = \"http-get:*:audio/wav:*\" /></item>");
  CHECK(res2.protocolInfo == "http-get:*:audio/wav:*");
  const TrackMeta res3 = parse(
      "<item><res protocolInfo=\"http-get:*:audio/mpeg:?a=1&amp;b=2\"/></item>");
  CHECK(res3.protocolInfo == "http-get:*:audio/mpeg:?a=1&b=2");

  // Only the first <res> counts, even if it has no protocolInfo.
  const TrackMeta resFirst = parse(
      "<item><res protocolInfo=\"first:*:audio/mpeg:*\"/><res protocolInfo=\"second:*:audio/ogg:*\"/></item>");
  CHECK(resFirst.protocolInfo == "first:*:audio/mpeg:*");
  const TrackMeta resNone = parse(
      "<item><res>http://x.y/nope</res><res protocolInfo=\"later:*:audio/ogg:*\"/></item>");
  CHECK(resNone.protocolInfo.empty());
  CHECK(resNone.empty());

  // Double-escaped DIDL-Lite: unescaped once, then parsed (inner &amp;amp;
  // ends up as a plain '&' in the values).
  const TrackMeta doubled = parse(
      "&lt;DIDL-Lite xmlns:dc=\"urn:x/dc/\" xmlns:upnp=\"urn:x/upnp/\"&gt;"
      "&lt;item id=\"1\"&gt;"
      "&lt;res protocolInfo=\"http-get:*:audio/mpeg:*\"&gt;http://x.y/s.mp3&lt;/res&gt;"
      "&lt;dc:title&gt;Double &amp;amp; Escaped&lt;/dc:title&gt;"
      "&lt;upnp:artist&gt;The Doubled&lt;/upnp:artist&gt;"
      "&lt;upnp:albumArtURI&gt;http://x.y/c.jpg?a=1&amp;amp;b=2&lt;/upnp:albumArtURI&gt;"
      "&lt;/item&gt;&lt;/DIDL-Lite&gt;");
  CHECK(doubled.title == "Double & Escaped");
  CHECK(doubled.artist == "The Doubled");
  CHECK(doubled.albumArtUri == "http://x.y/c.jpg?a=1&b=2");
  CHECK(doubled.protocolInfo == "http-get:*:audio/mpeg:*");

  // Double-escaped fragment without a DIDL-Lite root.
  const TrackMeta doubledFrag = parse("&lt;dc:title&gt;Frag &amp;amp; Title&lt;/dc:title&gt;");
  CHECK(doubledFrag.title == "Frag & Title");

  // Double-escaped DIDL-Lite inside a SOAP carry element.
  const TrackMeta doubledSoap = parse(
      "<s:Envelope><s:Body><CurrentURIMetaData>"
      "&lt;DIDL-Lite&gt;&lt;item&gt;&lt;dc:title&gt;Wrapped&lt;/dc:title&gt;"
      "&lt;upnp:artist&gt;Wrapper&lt;/upnp:artist&gt;&lt;/item&gt;&lt;/DIDL-Lite&gt;"
      "</CurrentURIMetaData></s:Body></s:Envelope>");
  CHECK(doubledSoap.title == "Wrapped");
  CHECK(doubledSoap.artist == "Wrapper");

  // A literal "&lt;" in ordinary text is not treated as double-escaped
  // markup when the document is otherwise normal.
  const TrackMeta literalEsc = parse(
      "<item><dc:title>Hearts &lt;3 and &lt;tags&gt;</dc:title>"
      "<upnp:album>Alb</upnp:album></item>");
  CHECK(literalEsc.title == "Hearts <3 and <tags>");
  CHECK(literalEsc.album == "Alb");

  // Missing, empty and malformed inputs yield an empty result.
  CHECK(parse("").empty());
  CHECK(parse("   \n\t  ").empty());
  CHECK(parse("not xml at all").empty());
  CHECK(parse("<DIDL-Lite></DIDL-Lite>").empty());
  CHECK(parse("<item></item>").empty());
  CHECK(parse("</dc:title>").empty());
  CHECK(parse("<dc:title/>").empty());
  CHECK(parse("<dc:title></dc:title>").empty());
  CHECK(parse("<dc:title").empty());
  CHECK(parse("<>").empty());
  CHECK(parse("<><>>").empty());
  CHECK(parse("<dc:title>Unclosed").title.empty());
  CHECK(parse("&lt;").empty());
  CHECK(parse("&lt;dc:title&gt;never closed").empty());
  // Complete fields before a truncated one are still kept.
  const TrackMeta partial = parse("<item><dc:title>Kept</dc:title><upnp:artist>Gone");
  CHECK(partial.title == "Kept");
  CHECK(partial.artist.empty());

  // Deeply nested markup must not overflow or hang.
  std::string deep = "<dc:title>";
  for (int i = 0; i < 2000; ++i) deep += "<x>";
  deep += "Deep";
  for (int i = 0; i < 2000; ++i) deep += "</x>";
  deep += "</dc:title>";
  CHECK(parse(deep).title == "Deep");

  // Unclosed nested markup must not hang either.
  std::string deepOpen = "<dc:title>";
  for (int i = 0; i < 2000; ++i) deepOpen += "<x><y>";
  CHECK(parse(deepOpen).empty());

  // A long run of stray '<' characters ends promptly and yields nothing.
  CHECK(parse(std::string(100000, '<')).empty());

  // Many items: the first item's fields win.
  std::string many;
  for (int i = 0; i < 5000; ++i) {
    many += "<item><dc:title>Track</dc:title><upnp:artist>Singer</upnp:artist></item>";
  }
  const TrackMeta manyMeta = parse(many);
  CHECK(manyMeta.title == "Track");
  CHECK(manyMeta.artist == "Singer");

  std::printf("%s (%d failure(s))\n", g_fail ? "FAILED" : "ok", g_fail);
  return g_fail ? 1 : 0;
}
