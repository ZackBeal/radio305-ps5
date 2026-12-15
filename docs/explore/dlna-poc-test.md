<!-- SPDX-License-Identifier: GPL-3.0-or-later -->
# DLNA PoC — how to live-test

Host-only Linux tool. Advertises us on the LAN, accepts DLNA/UPnP control
requests, and logs the audio URL a controller pushes. **It does NOT play
anything** — it proves the protocol chain end-to-end before we wire a real
decoder + sink.

See `docs/explore/next-sources.md` for the build order this fits into.

## Build

```sh
. ./.env.local
cmake --build "$HOSTBUILD" --target dlna-poc
```

Output: `$HOSTBUILD/dlna-poc`.

## Run

```sh
$HOSTBUILD/dlna-poc -n "My Test Box" -p 49200
```

Flags:

- `-n, --name <str>` — friendly name shown to controllers. Default `Radio 305 PoC`.
- `-p, --port <n>` — HTTP port (1-65535). Default `49200`.
- `-u, --uuid <str>` — override the device UUID. A `uuid:` prefix is added
  if you leave it off. Default is fixed so the device looks the same across
  runs.

Binds UDP `1900` (SSDP multicast) and TCP `<port>`. Advertises the first
non-loopback IPv4 of a running interface.

## Point a controller at it

Any DLNA controller on the same LAN should discover it. Good test apps:

- **VLC** (desktop): `Playback → Renderer → Scan` (or in older VLCs,
  enable "Renderer Discovery" in the playlist sidebar).
- **Phone (Android)**: BubbleUPnP, Hi-Fi Cast, Kinsky — all free, all let
  you browse LAN renderers and cast an audio file at one.
- **Phone (iOS)**: 8player, mconnect Player.
- **Windows**: right-click an audio file → *Cast to Device* → the renderer
  should appear once SSDP has run its M-SEARCH.
- **Manual**: `gupnp-tools`' `gupnp-universal-cp` lets you invoke
  `SetAVTransportURI` / `Play` by hand against our control URL.

## Expected output

On start:

```
[dlna] My Test Box
       local ip: 192.168.1.50
       http:     http://192.168.1.50:49200/desc.xml
       uuid:     uuid:...
       ready.
```

When a controller casts to us:

```
[dlna] SetAVTransportURI
       URI:  http://192.168.1.10:8200/MediaItems/1234.wav
       META: <DIDL-Lite ...> (truncated to 300 chars)
[dlna] Play
```

The URL + META is all we need to prove the chain works. We log but don't
fetch.

## Troubleshooting

- **Doesn't show up on the phone.** Controller and PoC must be on the same
  subnet. Many home routers block mDNS/SSDP between wifi bands or across
  guest networks; try wired. Some firewalls block inbound UDP 1900 — allow
  it.
- **`bind :1900 failed: permission denied`.** On Linux, UDP 1900 should be
  unprivileged, but some hardened distros disable low-port binding for
  users. Either run as root (not recommended) or grant the binary once:
  `sudo setcap cap_net_bind_service=+ep "$HOSTBUILD/dlna-poc"`.
- **Device appears but tapping Play does nothing audible.** Expected —
  we don't decode. Check stdout for the URL log line.
- **Controller only offers MP3 tracks and the request never arrives.** We
  advertise only PCM/WAV sinks (`audio/wav`, `audio/L16`, `audio/x-wav`).
  Most servers transcode on demand; some strict controllers won't offer a
  track they can't send verbatim. For the test, pick a WAV source or use a
  DLNA server (Plex, Jellyfin) that transcodes.
- **Running VLC on the same machine doesn't see it.** We now enable
  `IP_MULTICAST_LOOP` so same-host controllers work. If you still don't see
  it, check `iptables -L INPUT | grep 1900`.

## What's next

Once this is validated, next steps per `docs/explore/next-sources.md`:

1. Add the HTTP media fetcher (`src/dlna/media_fetcher.*`, in progress).
2. Wire the streaming MP3 decoder (`src/audio/streaming_mp3.*`, in progress)
   as the body-chunk consumer.
3. Write PCM into a TCP port the radio mixer reads (new `DlnaSink`).
4. Make it a separate PS5 payload (`dlna-radio.elf`) and expose as a
   channel in `StationSwitch`.
