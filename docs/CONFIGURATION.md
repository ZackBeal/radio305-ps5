# Configuration

Three things are configured on the console:

1. [`/data/spotify-radio/config.txt`](#spotify-radioelf-configtxt): the radio payload.
2. [`/data/soloist/slx.conf`](#soloist-slxconf): how the loader starts Soloist.
3. A few optional files that change behaviour while running ([see below](#optional-files)).

elfldr passes no command-line arguments to payloads, which is why settings come from files.

## `spotify-radio.elf`: `config.txt`

Location: `/data/spotify-radio/config.txt`. Read once at start; to apply changes, stop the payload (create `/data/spotify-radio/quit`), then send `ps5-spotify-radio.elf` again; it starts whichever parts aren't running.

Format: one `key=value` per line. Blank lines and lines starting with `#` are ignored; whitespace around key and value is trimmed. An unknown key is logged (`config: unknown key '…' (ignored)`) and skipped. Numeric values out of range are replaced and logged. Booleans: see each key (most treat anything but `0` as on).

The authoritative list is [`src/config.hpp`](../src/config.hpp) / [`src/config.cpp`](../src/config.cpp); a commented starting point is [`examples/spotify-radio.config.txt`](../examples/spotify-radio.config.txt).

### What plays

| Key | Default | Meaning |
|---|---|---|
| `source` | `net` | `net`: Spotify's audio from Soloist over TCP (the normal setup). `tone`: a 440 Hz test tone. `wav`: a looping WAV file (tests without Spotify). Anything else: the payload logs an error and exits. |
| `net_port` | `9204` | TCP port the `net` source listens on on the console. Range 1..65535. The `SR_PULSE_OUT` line in `slx.conf` must point at the same port. |
| `soloist_ws` | `127.0.0.1:9090` | Soloist's local WebSocket API (song, cover, skip, pause). Must match `--ws` in `slx.conf`. Empty = none. |
| `music` | `1` | `1`: your music folders are more inputs after Spotify. `0`: Spotify only. |
| `radio_dir` | `/data/spotify-radio/music` | Folder with your music: the songs right in it are one input, every subfolder is another. `/data/vi-patch/radio` is still scanned if present. USB drives are scanned too, at `/mnt/usb0` to `/mnt/usb7` + `/radio`. |
| `spotify_folder` | `Spotify` | Spotify's input name. A `radio_dir/<name>/` folder with a `station.txt` can give it a different name on the wheel. |
| `local_name` | `Local` | Name of the input made of the songs right in `radio_dir`. |
| `wav`, `title`, `artist`, `cover` | `/data/spotify-radio/test.wav`, `Test track`, (empty), (empty) | For `source=wav` / `tone` only: the file, the song line, and a JPEG/PNG for the wheel icon. |

### Where it plays

| Key | Default | Meaning |
|---|---|---|
| `sink` | `native` | `native`: our own mixer and station inside the game. `tcp`: raw s16le 48 kHz stereo served on port 9203 instead (debugging without the game). Anything else: error and exit. |
| `radio_station` | `thrillbilly` | The hidden station the payload takes over: `thrillbilly` (Thrillbilly Mud Club Radio), `vault` (The Vault Radio, **unproven**), or a station-name hash in hex. An invalid value is logged and falls back to `thrillbilly`. |
| `sigs` | `/data/sr/gta6-sigs.txt` | Optional: the game's addresses for another game version, exported on a PC with `sigscan` ([BUILDING](BUILDING.md#game-signatures)). The table for 01.002.001 is built in. A table with live checks is used only if at least three quarters match; an older export without checks is a last resort. |

### Sound

| Key | Default | Range | Meaning |
|---|---|---|---|
| `volume` | `100` | 0..100 | The station's own level. |
| `boost_db` | `6` | -24..18 | Make-up gain for Spotify in dB, with a peak limiter (`0` = off). Spotify is mastered quieter than GTA's stations. |
| `music_boost_db` | `0` | -24..18 | The same for your music files. |

### The wheel

| Key | Default | Meaning |
|---|---|---|
| `wheel_hint` | `1` | Show the button line (`[L2] [R2] Skip   Both: Input`) under the song. `0` = off. |
| `wheel_icon` | `1` | Album art (or the input's picture) on the station's wheel icon. `0`: the station keeps its own icon. |
| `live_label` | `1` | The open wheel shows a new song at once. `watch`: log only, don't refresh. `0`: off. |
| `song_line` | `0` | Experimental, **leave at 0**: `1` puts the song in the game's own song line, but the game only reads it once, so it keeps showing the first song (see `docs/design/song-line.md`; a v2 is being designed). |

### Album art and network

| Key | Default | Meaning |
|---|---|---|
| `dns` | (empty) | DNS server for cover downloads. Empty or `auto`: the console's own DNS server from its network settings; or an address, e.g. your router. |
| `ca_bundle` | `/data/soloist/ca-bundle.pem` | CA certificates (PEM) for HTTPS. Without a readable bundle, Spotify's covers fall back to plain HTTP. |
| `online_covers` | `0` | `1`: a local song with no cover of its own (and none in its folder) gets one looked up by artist and title (both are sent to the chosen service; HTTPS; needs a DNS server, see `dns`). Only the exact value `1` turns it on. Cached in `/data/spotify-radio/cover-cache`, misses included. |
| `cover_source` | `deezer` | `deezer` (the most-played version) or `musicbrainz` (ranked towards the original release). Anything else means `deezer`. |

## Soloist: `slx.conf`

Location: `/data/soloist/slx.conf`, read by `slx.elf` at start. One entry per line; [`examples/slx.conf`](../examples/slx.conf) is the working setup.

| Entry | Meaning |
|---|---|
| `exe=PATH` | The Linux Soloist binary (`/data/soloist/soloist`). |
| `arg=VALUE` | One argument for it; repeat the line for each. The example passes `-n` (the Connect device name, `PS5 Radio`), `--ws 127.0.0.1:9090`, `--data-dir` and `--cache-dir`. |
| `env=NAME=VALUE` | An environment variable (repeat). |
| `log=PATH` | stdout and stderr go here (`/data/soloist/slx.log`). |
| `stdin=PATH` | Optional: feed a file as standard input (for Soloist's one-time setup). |
| `supervised=1` | Optional: wait for `slx-sup.elf` to attach first. Not used by `sr-launch`. |

Environment variables used by the loader and its built-in fake libpulse:

| Variable | Meaning |
|---|---|
| `SLX_DNS` | DNS server for Soloist's own lookups (the console has no `/etc/resolv.conf` for payloads). Unset or `auto`: the console's own DNS server from its network settings; or an address, e.g. your router. |
| `SR_PULSE_OUT` | Where Soloist's audio goes. `tcp:127.0.0.1:9204` for the radio payload's `net_port`. |
| `SR_PULSE_VOLUME` | `fixed`: ignore the Spotify app's volume slider (the station always gets full-scale audio). `cubic` (default): follow it. |
| `SR_PULSE_LOG` | `1`: log every libpulse call (debugging). |

## Optional files

| File | Effect |
|---|---|
| `/data/spotify-radio/wheel-hint.txt` | Replaces the button line's text while running (picked up live): line 1 is used when there are several inputs, line 2 when there is one. The game's glyph markup, e.g. `~INPUT_SCRIPT_LT~`, works. |
| `<folder>/station.txt` | The wheel name of a music folder. |
| `<folder>/cover.png` or `cover.jpg` | The picture of a music folder. |
| `<radio_dir>/radio.txt` | `shuffle=0` and/or `tags=0` turn those off (both on by default). |
| `/data/spotify-radio/quit`, `/data/soloist/quit`, `/data/sr/quit` | Stop a part (see the [README](../README.md#install-and-quick-start)). |

State the payload keeps itself: `/data/spotify-radio/last-channel.txt` (the last input) and `/data/spotify-radio/cover-cache/`.

## Network access

If the console's internet access is blocked except for what it needs (recommended, so it can't reach Sony's update servers), allow:

| For | Hosts | Port |
|---|---|---|
| Spotify (Soloist: login, audio, album art) | `spotify.com`, `spotifycdn.com`, `spotifycdn.net`, `scdn.co`, `audio-ak-spotify-com.akamaized.net`, `audio4-ak-spotify-com.akamaized.net`, `heads4-ak-spotify-com.akamaized.net` | any (not narrowed down yet) |
| Covers for local songs without one (`online_covers=1`), `cover_source=deezer` (default) | `api.deezer.com`, `cdn-images.dzcdn.net` | 443 |
| ... or `cover_source=musicbrainz` | `musicbrainz.org`, `coverartarchive.org`, `archive.org` | 443 (the Cover Art Archive also redirects through 80) |

Album art is fetched over HTTPS and checked against `ca_bundle`. With `online_covers=1`, the artist and title of each local song without a cover of its own are sent to the chosen service's search once. Deezer ranks by popularity (for a classic that can be a greatest-hits album); MusicBrainz plus the Cover Art Archive are ranked towards the original release.

Domain-based firewall rules (UniFi and similar) only see names the gateway itself resolves: if the console uses its own DNS server, let that server forward to the gateway.
