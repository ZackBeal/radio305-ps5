# Configuration

Three things are configured on the console:

1. [`/data/radio305/config.txt`](#radio305-coreelf-configtxt): the radio payload.
2. [`/data/soloist/slx.conf`](#soloist-slxconf): how the loader starts Soloist.
3. A few optional files that change behaviour while running ([see below](#optional-files)).

elfldr passes no command-line arguments to payloads, which is why settings come from files.

## `radio305-core.elf`: `config.txt`

Location: `/data/radio305/config.txt`. Read once at start. To apply changes, stop the watchdog (`/data/radio305/launcher/quit`), stop the radio (`/data/radio305/quit`), then send `radio305.elf` again.

Format: one `key=value` per line. Blank lines and lines starting with `#` are ignored; whitespace around key and value is trimmed. An unknown key is logged (`config: unknown key '…' (ignored)`) and skipped. Numeric values out of range are replaced and logged. Booleans: see each key (most treat anything but `0` as on).

The authoritative list is [`src/config.hpp`](../src/config.hpp) / [`src/config.cpp`](../src/config.cpp); a commented starting point is [`examples/radio305.config.txt`](../examples/radio305.config.txt).

### What plays

| Key | Default | Meaning |
|---|---|---|
| `source` | `net` | `net`: Spotify's audio from Soloist over TCP (the normal setup). `tone`: a 440 Hz test tone. `wav`: a looping WAV file (tests without Spotify). Anything else: the payload logs an error and exits. |
| `net_port` | `9204` | TCP port the `net` source listens on on the console. Range 1..65535. The `SR_PULSE_OUT` line in `slx.conf` must point at the same port. |
| `net_bind` | `127.0.0.1` | IPv4 bind address for the audio input and the TCP debug sink. For a PC bridge or remote debug client, use the console's LAN address or `0.0.0.0` for all interfaces. An invalid address falls back to loopback. |
| `soloist_ws` | `127.0.0.1:9090` | Soloist's local WebSocket API (song, cover, skip, pause). Must match `--ws` in `slx.conf`. Empty = none. |
| `spotify` | `1` | `0` turns the Spotify input off at start; anything else leaves it on. The **Spotify Input** row in the Settings menu writes this key. |
| `music` | `1` | `1`: your music folders are more inputs after Spotify. `0`: Spotify only. |
| `radio_dir` | `/data/radio305/music` | Folder with your music: the songs right in it are one input, every subfolder is another. `/data/vi-patch/radio` is still scanned if present. USB drives are scanned too, at `/mnt/usb0` to `/mnt/usb7` + `/radio`. |
| `spotify_folder` | `Spotify` | Spotify's input name. A `radio_dir/<name>/` folder with a `station.txt` can give it a different name on the wheel. |
| `local_name` | `Local` | Name of the input made of the songs right in `radio_dir`. |
| `wav`, `title`, `artist`, `cover` | `/data/radio305/test.wav`, `Test track`, (empty), (empty) | For `source=wav` / `tone` only: the file, the song line, and a JPEG/PNG for the wheel icon. |

### Inputs: AirPlay and DLNA

Both run natively in `radio305-core.elf`: no slx, no Soloist. Both are off by default. Turn them on here, or with the **AirPlay Input** and **DLNA Input** rows in the [in-game Settings menu](#in-game-settings-menu). A `*_port`, `*_name` or `*_bind` change is read at the next start.

| Key | Default | Range | Meaning |
|---|---|---|---|
| `airplay` | `0` | `1` on; anything else off | AirPlay 1 (RAOP) input. Off: no mDNS listener and no RTSP listener. |
| `airplay_port` | `9206` | 1..65535; `0` or non-numeric gives 9206 | TCP port of the RAOP RTSP server. The audio, control and timing UDP ports are picked by the console and sent to the sender. |
| `airplay_name` | `Radio 305` | Text, trimmed; empty gives `Radio 305` | The name AirPlay senders show. |
| `airplay_bind` | (empty) | IPv4; an invalid value is cleared | Optional bind address. Empty: the console's LAN address is auto-detected. |
| `dlna` | `0` | `1` on; anything else off | DLNA MediaRenderer input (MP3, WAV, raw L16). Off: no SSDP and no HTTP listener. |
| `dlna_port` | `9205` | 1..65535, clamped | HTTP/SOAP port of the renderer. Discovery uses SSDP on UDP 1900. |
| `dlna_name` | `Radio 305` | Text; empty gives `Radio 305` | The name DLNA apps show. |
| `dlna_bind` | (empty) | IPv4; an invalid value is cleared | Optional bind address, as for `airplay_bind`. |

### Where it plays

| Key | Default | Meaning |
|---|---|---|
| `sink` | `native` | `native`: our own mixer and station inside the game. `tcp`: raw s16le 48 kHz stereo served on port 9203 instead (debugging without the game). Anything else: error and exit. |
| `radio_station` | `thrillbilly` | The hidden station the payload takes over: `thrillbilly` (Thrillbilly Mud Club Radio), `vault` (The Vault Radio, **unproven**), or a station-name hash in hex. An invalid value is logged and falls back to `thrillbilly`. |
| `sigs` | `/data/radio305/gta6-sigs.txt` | Optional: the game's addresses for another game version, exported on a PC with `sigscan` ([BUILDING](BUILDING.md#game-signatures)). The table for 01.002.001 is built in. A checked table is used only if at least three quarters of its live checks match. |
| `sigs_unchecked` | `0` | `1`: allow an old export without live checks, only when no checked table matches. A table that fails its live checks remains refused. |

### Sound

| Key | Default | Range | Meaning |
|---|---|---|---|
| `volume` | `100` | 0..100 | The station's own level. |
| `boost_db` | `6` | -24..18 | Make-up gain for Spotify in dB, with a peak limiter (`0` disables make-up gain). Spotify is mastered quieter than GTA's stations. |
| `music_boost_db` | `0` | -24..18 | The same for your music files. |
| `airplay_boost_db` | `6` | -24..18 | Make-up gain for AirPlay in dB, with a peak limiter. AirPlay uses a fixed unity digital volume, so the phone's volume slider is ignored (as with Spotify Connect). |

### The wheel

| Key | Default | Meaning |
|---|---|---|
| `wheel_hint` | `auto` | The button line under the song: `[△] Pause   [L2]/[R2] Skip   [L2]+[R2] Input`. Modes: `off` (hidden), `minimal` (Pause and Skip only; shows Input when neither applies), `auto` (full line at first; collapses to minimal after you use it or after 3 wheel opens; re-expands on an input switch), `always` (full line always). Legacy `0` = `off`, `1` = `always`. |
| `wheel_icon` | `1` | Album art (or the input's picture) on the station's wheel icon. `0`: the station keeps its own icon. |
| `live_label` | `1` | The open wheel shows a new song at once. `watch`: log only, don't refresh. `0`: off. |
| `song_line` | `0` | Experimental, **leave at 0**: `1` puts the song in the game's own song line, but the game only reads it once, so it keeps showing the first song (see `docs/design/song-line.md`; a v2 is being designed). |

### Album art and network

| Key | Default | Meaning |
|---|---|---|
| `dns` | (empty) | DNS server for cover downloads. Empty or `auto`: the console's own DNS server from its network settings; or an address, e.g. your router. |
| `ca_bundle` | `/data/soloist/ca-bundle.pem` | CA certificates (PEM) for HTTPS. Without a readable bundle, Spotify's covers fall back to plain HTTP. |
| `online_covers` | `0` | `1`: a local song with no cover of its own (and none in its folder) gets one looked up by artist and title (both are sent to the chosen service; HTTPS; needs a DNS server, see `dns`). Only the exact value `1` turns it on. Cached in `/data/radio305/cover-cache`, misses included. The Online Covers row in the Settings menu appears only when a DNS server was found. |
| `cover_source` | `deezer` | `deezer` (the most-played version) or `musicbrainz` (ranked towards the original release). Anything else means `deezer`. |

## In-game Settings menu

With `settings_menu=1` (the default), Pause > Settings > Audio has a **Radio 305** section. Its rows, in menu order:

| Row | Control | Range | Saved as |
|---|---|---|---|
| Radio Volume | slider | 0..100, steps of 5 | `volume` |
| Spotify Gain (dB) | slider | -24..18 dB, steps of 1 | `boost_db` |
| Local Music Gain (dB) | slider | -24..18 dB, steps of 1 | `music_boost_db` |
| AirPlay Gain (dB) | slider | -24..18 dB, steps of 1 | `airplay_boost_db` |
| Spotify Input | on/off | | `spotify` |
| Local Music Input | on/off | | `music` |
| DLNA Input | on/off (default off) | | `dlna` |
| AirPlay Input | on/off (default off) | | `airplay` |
| Online Covers | stepper: 1 None, 2 Deezer, 3 MusicBrainz | | None: `online_covers=0`. Deezer: `online_covers=1` and `cover_source=deezer`. MusicBrainz: `online_covers=1` and `cover_source=musicbrainz` |
| Wheel Album Art | on/off | | `wheel_icon` |
| Wheel Button Hint | stepper: 1 Off, 2 Minimal, 3 Auto, 4 Always | | `wheel_hint=off`, `minimal`, `auto`, `always` |
| Live Label Mode | stepper: 1 Off, 2 Watch, 3 Active | | `live_label=0`, `live_label=watch`, `live_label=1` |

The section has at most 12 rows. Online Covers is the one that can be missing: it needs a DNS server (see `dns`).

How the menu and the file stay in sync:

- A changed row applies at once and saves its key to `config.txt`. Only the changed keys are rewritten: comments, other keys and line endings stay as they are, and the file is replaced atomically. If the save fails, the change still applies for this session and the radio log says `settings: cannot save the changed settings`.
- `config.txt` is read once, at start. A hand edit made while the radio runs takes effect at the next start, and a later menu change rewrites only the key it changes.
- The input rows switch the same inputs as L2 + R2 on the wheel. DLNA Input and AirPlay Input start or stop their receivers at once; while off, they run no sockets and no threads.
- Gains are whole decibels in the menu.
- The section is installed while the radio runs, once the game's menu is ready, and removed on exit. The radio log says `native: settings menu installed` when it is on, `native: settings menu not ready yet` while it retries, or `native: settings menu refused` if the game's menu isn't the one it expects. The config keys keep working either way.

## Soloist: `slx.conf`

Location: `/data/soloist/slx.conf`, read by `slx.elf` at start. One entry per line; [`examples/slx.conf`](../examples/slx.conf) is the working setup.

| Entry | Meaning |
|---|---|
| `exe=PATH` | The Linux Soloist binary (`/data/soloist/soloist`). |
| `arg=VALUE` | One argument for it; repeat the line for each. The example passes `-n` (the Connect device name, `PS5 Radio (console)`), `--ws 127.0.0.1:9090`, `--data-dir` and `--cache-dir`. |
| `env=NAME=VALUE` | An environment variable (repeat). |
| `log=PATH` | stdout and stderr go here (`/data/soloist/slx.log`). |
| `stdin=PATH` | Optional: feed a file as standard input (for Soloist's one-time setup). |
| `supervised=1` | Optional: wait for `slx-sup.elf` to attach first. Not used by `sr-launch`. |

Environment variables used by the loader and its built-in fake libpulse:

| Variable | Meaning |
|---|---|
| `SLX_DNS` | DNS server for Soloist's own lookups (the console has no `/etc/resolv.conf` for payloads). Unset or `auto`: the console's own DNS server from its network settings; or an address, e.g. your router. |
| `SR_PULSE_OUT` | Where Soloist's audio goes. `tcp:127.0.0.1:9204` for the radio payload's `net_port`. |
| `SR_PULSE_VOLUME` | `fixed` (set in the bundled config): ignore the Spotify app's volume slider. `cubic` (the loader's default when unset): follow it. |
| `SR_PULSE_LOG` | `1`: log every libpulse call (debugging). |

## Optional files

| File | Effect |
|---|---|
| `/data/radio305/wheel-hint.txt` | Replaces the button line's text while running (picked up live): line 1 is used when there are several inputs, line 2 when there is one. The game's glyph markup, e.g. `~INPUT_SCRIPT_LT~`, works. |
| `<folder>/station.txt` | The wheel name of a music folder. |
| `<folder>/cover.png` or `cover.jpg` | The picture of a music folder. |
| `<radio_dir>/radio.txt` | `shuffle=0` and/or `tags=0` turn those off (both on by default). |
| `/data/radio305/quit`, `/data/soloist/quit`, `/data/radio305/launcher/quit` | Stop a part (see the [README](../README.md#stop-restart-update)). |

State the payload keeps itself: `/data/radio305/last-channel.txt` (the last input) and `/data/radio305/cover-cache/`.

## Network access

If the console's internet access is blocked except for what it needs (recommended, so it can't reach Sony's update servers), allow:

| Used by | When | Hosts | Port |
|---|---|---|---|
| DNS lookups (radio and Soloist) | When a host below is needed | The console's DNS server (`dns=auto`, `SLX_DNS=auto`), or the address you set | UDP 53 |
| Spotify (Soloist) | Login, playback and Connect | `spotify.com`, `spotifycdn.com`, `spotifycdn.net`, `scdn.co`, `audio-ak-spotify-com.akamaized.net`, `audio4-ak-spotify-com.akamaized.net`, `heads4-ak-spotify-com.akamaized.net` | any (not narrowed down yet; mostly 443) |
| Spotify cover images (radio) | Spotify artwork on the wheel icon | The image URL Soloist reports, normally Spotify's image CDN under `scdn.co` | 443 (80 for the fallback without a readable CA bundle) |
| Deezer cover lookup (radio) | `online_covers=1`, `cover_source=deezer` (default source), and no embedded or folder cover | `api.deezer.com` (artist/title search), `cdn-images.dzcdn.net` (image) | 443 |
| MusicBrainz cover lookup (radio) | Same as above, with `cover_source=musicbrainz` | `musicbrainz.org`, `coverartarchive.org`, `archive.org` | 443 (the Cover Art Archive also redirects through 80) |
| AirPlay senders (phones, computers) | `airplay=1`, or AirPlay Input on | Your LAN only: mDNS `224.0.0.251` (UDP 5353), RTSP on `airplay_port` (TCP 9206), and the audio, control and timing UDP ports the console picks and reports to the sender | local network |
| AirPlay remote control (DACP) | A sender that supports it, while AirPlay is in use | The sender's DACP service, found over mDNS, on your LAN | local network |
| DLNA control points | `dlna=1`, or DLNA Input on | SSDP `239.255.255.250` (UDP 1900) and HTTP on `dlna_port` (TCP 9205) | local network |

HTTPS artwork downloads are checked against `ca_bundle`. With `online_covers=1`, the artist and title of each local song without an embedded or folder cover are sent to the chosen service's search once; results and misses are cached in `/data/radio305/cover-cache`. Deezer only supplies artwork, with no account or music playback. It ranks by popularity (for a classic that can be a greatest-hits album); MusicBrainz plus the Cover Art Archive are ranked towards the original release. With `online_covers=0` (default), local songs make no requests.

Connect discovery, FTP and elfldr (port 9021) use the local network. The audio input (9204), optional TCP debug sink (9203) and bundled Soloist WebSocket API (9090) default to loopback. Only change `net_bind` when you need a remote audio connection. If you bind to a specific LAN address and use on-console Soloist, set `SR_PULSE_OUT` to that same address. AirPlay and DLNA listen on the console's LAN address (auto-detected unless `airplay_bind` or `dlna_bind` is set). Radio 305 itself makes no telemetry or update checks.

Domain-based firewall rules (UniFi and similar) only see names the gateway itself resolves: if the console uses its own DNS server, let that server forward to the gateway.

## Troubleshooting

See the [README](../README.md#troubleshooting) for log locations and initial checks.

| Symptom | Look for / try |
|---|---|
| The station isn't on the wheel | For `no signature table fits this game version`, check your game version and [game signatures](BUILDING.md#game-signatures). For `signature value '…' missing`, remove the outdated `gta6-sigs.txt` to try the built-in table. Another mod already managing the station can prevent it from loading. |
| Station there, no sound | `native: off air` means the station isn't tuned. For local music, check the folder and file formats. For Spotify, look for `now playing` in the radio log. |
| No album art | The radio log's `dns:` line names the DNS server in use; set `dns=` to your router's address if it found none. `http:` / `soloist: cover …` lines name the failing host; see [network access](#network-access). |
| L2/R2 do nothing | The wheel must be open on the station (`radio wheel open on our station` in the log). |
| Crackles or gaps | Check the radio log's `5 s:` summary for underruns. |
| The game shows Thrillbilly's own name/icon after a crash | Start the radio again in the same game session to recover its saved state. Restarting the game also resets it. |
| No Radio 305 section in Pause > Settings > Audio | Set `settings_menu=1`, then look for `native: settings menu` in the radio log: `installed` when it works; `refused` means the game's menu isn't the one the payload expects; `not ready yet` is retried. |
| AirPlay or DLNA doesn't appear on the phone or app | Look for `airplay:` or `dlna:` in `/data/radio305/radio305.log` (for example, a port that is already in use). Both need the same local network as the sender. |

To reset Soloist's saved setup, stop its loader, delete `/data/soloist/data`, upload `/data/soloist/api-key.txt` again and resend the payload. To rename the Connect device, change `-n` in `slx.conf`.
