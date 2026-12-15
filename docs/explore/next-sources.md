<!-- SPDX-License-Identifier: GPL-3.0-or-later -->
# Exploration: new audio sources (DLNA, AirPlay, YouTube)

Status: **exploratory, no commitments.** Written 2026-12-12.

## Goal

Add sources beyond Spotify + local folders, prioritising minimum new surface area,
no new accounts or SDKs on our side, and no DRM plumbing.

## Framing

The radio's architecture is already source-agnostic below the sink:

```
<producer>  ──PCM 48k stereo──▶  TCP 127.0.0.1:<port>  ──▶  NativeSink  ──▶  mixer slot 0
                                                              (one at a time)
```

Spotify today = Soloist + fakepulse → 9204. "Local" = radio code reading
`radio_dir`. Adding a source = another producer + another `*Sink` and another
channel in `StationSwitch`. The mixer and the takeover stay untouched.

L2+R2 already cycles channels. New order would be:

    Spotify  →  Local  →  DLNA  →  AirPlay  →  Spotify ...

Only one channel feeds the mixer at a time, so fanout stays trivial.

## What each service costs us

### DLNA (UPnP AV MediaRenderer)

- **Role:** PS5 advertises itself on the LAN. A phone/PC/NAS (Plex, Jellyfin,
  VLC, Windows "Cast to") pushes a track URL at us; we HTTP-GET the URL and
  decode.
- **Protocol:** SSDP (UDP 1900 multicast) + SOAP over HTTP + GENA events.
  Open, frozen, no DRM.
- **Services to implement:** AVTransport (SetAVTransportURI, Play/Pause/Stop,
  position), RenderingControl (volume/mute), ConnectionManager (sink protocol
  list).
- **Decoder:** can be skipped for MVP — advertise PCM/WAV only, let the server
  transcode. Later add minimp3 (public-domain MP3) and optionally FLAC/AAC.
- **Footprint estimate:** ~2–4 KLOC new code, no new big dependencies. mbedTLS
  and HTTP client already in `src/net/`.
- **Legal:** none (open standard).

**Library options surveyed:**

| Library | License | Fit | Note |
|---|---|---|---|
| gmrender-resurrect | GPL | OK | Needs libgupnp+GLib, heavy. |
| mUPnP for C | BSD-ish | Good | Runs on ESP32, proof of smallness. |
| tiny_dlna (pschatzmann) | MIT | Good shape | Arduino-first; needs POSIX backing. |
| Roll our own | — | Best | ~3× cheaper than wrangling glib, and matches how we already write small network code. |

Recommendation: **roll our own**, modelled on `src/net/` style.

### AirPlay 1 ("classic")

- **Role:** iPhone/macOS "AirPlay" button shows us. Anything playing on the
  phone (Apple Music, YouTube, Podcasts, Safari) can land on us.
- **Protocol:** mDNS/Bonjour for discovery, RTSP for session setup,
  RTP for audio. One format: ALAC 16-bit 44.1 kHz stereo.
- **Dependencies:** mDNS responder (small if homegrown), ALAC decoder
  (small, shairport-sync ships one). No PTP/nqptp. No low ports. No ffmpeg.
- **Footprint estimate:** ~5–10 KLOC, dominated by mDNS and RTSP state.
- **Churn:** low. AP1 has been stable for years because iOS still advertises it
  as a fallback.
- **Caveat:** some modern iOS apps assume AP2 and will NOT fall back to AP1.
  In practice Apple Music and Safari fall back fine; YouTube on iOS is less
  predictable. Needs a real-device check.

### AirPlay 2

- Everything above, **plus** nqptp (separate daemon, UDP 319/320, exclusive),
  libplist, libsodium, libgcrypt, ffmpeg (for AAC `fltp`), libsoxr.
- shairport-sync's AP2 support is reverse-engineered; the project explicitly
  disclaims future stability (nqptp interface version was bumped 10→11 in 2026
  and broke mismatched builds).
- Big binary, two processes, low-port binding (untested on our payloads).
- **Verdict:** parked. Revisit only if AP1 fallback turns out to be poor.

### YouTube

- **Google Cast receiver** — symmetric to AirPlay for the Google side.
  Protocol is messy (mDNS + protobuf + a DRM-adjacent handshake) and Google
  can and does break third-party receivers. Not worth the maintenance.
- **yt-dlp URL resolution** — no text input on a radio wheel, so would need
  a companion UI. Legally grey, breaks on YouTube signature changes. Bad fit.
- **Verdict:** skip native. Users get YouTube by:
  - casting from the iPhone YouTube app over AirPlay, or
  - using a phone-side DLNA bridge, or
  - downloading tracks and serving them via their own DLNA server.

### Apple Music native

- No Linux SDK. FairPlay DRM on everything. **Not viable** without a desktop
  OS. Users get Apple Music through AirPlay (iPhone/Mac side handles DRM).

## Proposed build order

1. **DLNA PCM-only MVP** — new process `dlna-radio.elf` doing SSDP + 3 SOAP
   services + HTTP-GET + PCM/WAV passthrough to a new TCP port. New
   `DlnaSink` and `StationSwitch` channel. Metadata (DIDL-Lite) maps to our
   existing `Display{name, song, picture}`. ~2 weeks.
2. **DLNA + MP3 decode** — add minimp3, drop the "server must transcode"
   requirement. ~few days.
3. **Classic AirPlay (AP1)** — new process `airplay-radio.elf`. mDNS advertise,
   RTSP, RTP, ALAC. ~month.
4. **Revisit AP2** — only if AP1 fallback fails in the field.

## Design notes

- **One process per source**, same pattern as slx (Soloist runner). Keeps the
  sr-launch supervised-restart semantics, isolates crashes, keeps the radio
  payload small.
- **Static port assignment**: 9204 (Spotify today), 9205 (DLNA), 9206 (AirPlay).
- **MetadataSink** already covers name/song/picture updates; sources push into
  it the same way `SoloistLink` does today.
- **Idle UX**: `StationSwitch::showSpotify`-style status composition applies
  verbatim to the new sources ("Nothing playing / Point your DLNA controller at
  '<name>'").
- **No shared decoders** across sources — each source links what it needs.
- **Takeover hint line**: "[L2] [R2] Skip   Both: Input" still works; Input
  cycles channels.

## Open questions (before any code)

1. **Can our payloads bind to multicast UDP 1900 and send SSDP?** Probably yes
   (we already send multicast klog), but needs a 20-line host smoke test on
   the console first.
2. **Does the PS5 advertise its own Bonjour/mDNS?** If yes, conflict risk when
   we add an mDNS responder for AirPlay 1. The console's Remote Play uses
   mDNS-adjacent discovery; check before the AP1 stage.
3. **minimp3 licensing** — CC0 / public domain, patent-expired. Confirmed.
   Keep in mind if we add FLAC (BSD) or AAC (patent-encumbered until recently;
   fdk-aac is still not clearly free for commercial use — avoid, prefer that
   servers transcode).
4. **Metadata album art for DLNA**: controllers send a URL in DIDL-Lite
   `<upnp:albumArtURI>`. We'd fetch, resize/BC7-encode, hand to StationIcon.
   Reuse existing `src/art/` + `src/net/` paths.

## Risks

- **mDNS collision** on the console (unknown). Fallback: ship DLNA first, learn
  the networking surface, then do AP1.
- **Binary growth**: each new source adds a process. External disk is the
  storage; `/home` is tight. Keep producers self-contained; no shared .so.
- **Supervision**: sr-launch's crash backoff (new in v1.0.2) must cover the
  new processes the same way it covers slx.
- **Wheel clutter**: four channels means more L2+R2 taps to cycle. Accept for
  now; revisit if users complain.

## Not-doing list

- AirPlay 2, Google Cast receiver, native YouTube, native Apple Music, native
  Tidal/Qobuz/anything-with-DRM. All of these are either covered transitively
  through DLNA/AirPlay or not viable on this platform.
