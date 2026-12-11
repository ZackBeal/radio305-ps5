<p align="center">
  <img src="docs/images/banner.svg" alt="Radio 305 on a neon-lit cassette car stereo" width="1200">
</p>

# Radio 305

**Your music on the GTA VI radio wheel.**

Radio 305 is a custom radio station for GTA VI on PS5, named for Miami's area code. Play music from folders on the console or a USB drive, or stream Spotify through your own Soloist client. Both use the same radio engine, designed to take more inputs over time.

> **Tested with: PS5 firmware 4.03, GTA VI PPSA38500 01.002.001.** Other firmware or game versions may not work.

**On this page:** [Features](#features-at-a-glance) · [Screenshots](#screenshots) · [Quick start](#install-and-quick-start) · [In the game](#in-the-game) · [Configuration](#configuration) · [Troubleshooting](#troubleshooting) · [Build](#building-from-source)

## Features at a glance

- **Native playback.** Everything runs on the console, with no PC needed for playback. Audio goes through GTA VI's radio mixer, keeping its spatial audio, ducking and pause behavior.
- **Built into the wheel.** The hidden Thrillbilly station shows the active input's name, live song text and album art on its wheel icon. L2/R2 skip tracks or switch inputs right on the wheel.
- **Checked against the running game.** Radio 305 uses a built-in table derived from game signatures. It validates the table live and refuses to install without a matching table. It never stops the game or attaches a debugger (`ptrace`).
- **Clean shutdown.** On normal exit it restores the station, artwork and mixer hook it owns. It steps aside if another mod hooks the same now-playing function. Coexistence with frame generation has been tested.

## Screenshots

<p align="center">
  <img src="docs/images/wheel.gif" alt="The radio wheel open on Radio 305: R2 skips through Spotify songs, the title, artist and album art update live, then L2+R2 switches to the Local input" width="640">
</p>

## The radio engine

![Radio 305 audio flow: radio305.elf starts slx.elf and radio305-core.elf; optional Spotify via Soloist and local music from console folders or USB feed the core, which plays through the GTA VI radio mixer.](docs/audio-flow.svg)

| Part | What it is |
|---|---|
| `radio305.elf` | The only payload you send. It creates the default setup and starts and monitors the bundled components. |
| `slx.elf` | Runs your copy of Spotify's Linux Soloist client unmodified and forwards its audio locally. |
| `radio305-core.elf` | Plays local files or Spotify through the game's radio and updates the wheel. |

See [Architecture](docs/ARCHITECTURE.md) for how the components fit together.

## Requirements

- A PS5 running homebrew with **elfldr** (listening on port 9021) and **kstuff**, and an **FTP server** to copy files over. Never let the console update its firmware.
- Your own copy of GTA VI. See the tested version above.
- **Local music** needs no account, Soloist or API key.
- **Optional Spotify input** requires your own **Spotify Premium** account, **Soloist for Linux x86-64** (tested with v2.0.0) and **Soloist API key**. Spotify prohibits redistribution of Soloist archives and binaries; neither is included in this repository or its releases.

## Install and quick start

1. From the **Releases** page of `radio305-ps5` on GitHub, download `radio305.elf`, `radio305-core.elf`, `slx.elf` and `SHA256SUMS` from the same release into one directory. Run `sha256sum -c SHA256SUMS` there and check that all three files report `OK`. Alternatively, [build from source](#building-from-source).
2. Load homebrew and start the FTP server. Set up either or both inputs:

   | Input | Setup |
   |---|---|
   | Local music | Upload files to `/data/radio305/music/` (create it if needed), or plug in a USB drive with a `radio/` folder. If upgrading, let the first launch migrate your existing folder before creating a new one. |
   | Spotify | Download the [Linux x86-64 Soloist archive](https://developer.spotify.com/documentation/soloist/reference/downloads-and-updates) from Spotify and create your own [Soloist API key](https://developer.spotify.com/documentation/soloist/concepts/authentication). Create `/data/soloist` if needed. Upload the `soloist` executable to `/data/soloist/soloist` and the key as `/data/soloist/api-key.txt`. |

3. Send `radio305.elf` to elfldr. In Bash, replace `192.0.2.1` with your console's address: `cat radio305.elf > /dev/tcp/192.0.2.1/9021`. Start GTA VI if it isn't running; Radio 305 waits for the game's radio.
4. Tune to the last station on the radio wheel. Press **L2 + R2** to cycle to the input you want. For Spotify, open the app on your phone on the same network, select **Radio 305** in the device picker and start playback.

On first run, the launcher creates the data directories and writes missing configs and the release's TLS CA bundle (`/data/soloist/ca-bundle.pem`) without overwriting existing files. It automatically migrates an existing `/data/spotify-radio` to `/data/radio305`.

**Stop** a part by creating its `quit` file (an empty upload over FTP is enough):

| File | Stops |
|---|---|
| `/data/radio305/quit` | Radio core: restores the station and mixer hook, then exits |
| `/data/soloist/quit` | Soloist's loader |
| `/data/radio305/launcher/quit` | The watchdog only (the payloads keep running) |

After a console reboot, load homebrew again and resend `radio305.elf`.

When Soloist saves the API key, a PS5 notification confirms success and `api-key.txt` is removed. If it remains, check `/data/soloist/slx.log`. Keep the key and `/data/soloist/data` private. To start over, stop the loader, delete that directory, upload `api-key.txt` again and resend the payload. To rename the Connect device, change `-n` in `/data/soloist/slx.conf`.

## Network access

Local music needs no internet at all. Everything else is outbound only; nothing listens on the internet side.

**Outbound connections**

| Used by | When | Hosts | Port |
|---|---|---|---|
| DNS lookups (radio and Soloist) | whenever a host below is needed | the console's DNS server (`dns=auto`, `SLX_DNS=auto`), or the address you set | UDP 53 |
| Spotify (Soloist) | Spotify input: login, playback, Connect | `spotify.com`, `spotifycdn.com`, `spotifycdn.net`, `scdn.co`, `audio-ak-spotify-com.akamaized.net`, `audio4-ak-spotify-com.akamaized.net`, `heads4-ak-spotify-com.akamaized.net` | any (not narrowed down yet; mostly 443) |
| Spotify cover images (radio) | Spotify input: the wheel icon | the image URL Soloist reports, normally Spotify's image CDN under `scdn.co` | 443 |
| Deezer cover lookup (radio) | `online_covers=1`, `cover_source=deezer` (the default source): a local song with no embedded or folder cover | `api.deezer.com` (search by artist and title), `cdn-images.dzcdn.net` (the image) | 443 |
| MusicBrainz cover lookup (radio) | `online_covers=1`, `cover_source=musicbrainz` | `musicbrainz.org`, `coverartarchive.org`, `archive.org` | 443 (the Cover Art Archive also redirects through 80) |

The Deezer lookup only fetches artwork: no account, no music from Deezer. It sends the artist and title of each local song without a cover once, and caches the answer (misses included) in `/data/radio305/cover-cache`. With `online_covers=0` (the default) no request is made for local songs.

**Local network and the console itself**

| What | Where |
|---|---|
| Spotify Connect (your phone finds "Radio 305" and hands playback to it) | your local network: phone and console on the same network |
| FTP and the payload loader (port 9021) | your local network |
| Radio payload and Soloist | `127.0.0.1` only (audio on 9204, Soloist's API on 9090) |

No telemetry and no update checks. Recommended: block the console's internet except for the hosts above, so it can't reach Sony's update servers. Domain-based firewall rules only see names the gateway itself resolves, so let the console's DNS server forward to the gateway (details in [docs/CONFIGURATION.md](docs/CONFIGURATION.md#network-access)).

## In the game

The station is **Thrillbilly Mud Club Radio**, a station the game hides: the payload puts it on the wheel (last place), renames it after the input that's playing and shows the song under it. The station is replaced everywhere in the game, including its in-world speakers.

| With the radio wheel open on the station | Does |
|---|---|
| **R2** (tap) | next song |
| **L2** (tap) | previous song (Spotify: after the first few seconds, back to the song's start) |
| **L2 + R2** together | next input: Spotify → your music folders → Spotify (empty folders are skipped) |

- Taps fire on release. A trigger already held when the wheel opens, or held longer than 1.5 s, never skips.
- **Inputs:** Spotify, then the songs directly in `/data/radio305/music` (shown as “Local”), then one input per subfolder there and in `radio/` on USB. Local files can be MP3, FLAC, WAV or Ogg Vorbis. Leaving Spotify pauses it; coming back resumes it. The last input is remembered. See [optional files](docs/CONFIGURATION.md#optional-files) for folder names, covers, shuffle and tags.
- **Album art:** Spotify's cover follows each track on the wheel icon. Local songs use their embedded cover, then their folder's picture, then (opt-in) one looked up online, then a plain "no artwork" picture.
- **Volume:** Spotify gets +6 dB with a peak limiter so it matches GTA's stations. The Spotify app's volume slider is ignored (`SR_PULSE_VOLUME=fixed` in `slx.conf`).
- **On foot:** the game decides. When it keeps the car's radio alive (it depends on how you leave the car), the station keeps playing.

## Configuration

`/data/radio305/config.txt` holds `key=value` lines. See [`examples/radio305.config.txt`](examples/radio305.config.txt) for a starting point.

| Key | Default | Meaning |
|---|---|---|
| `dns` | (empty; shipped config: `auto`) | DNS server for album art. Empty or `auto` uses the console's DNS settings; an address overrides them. |
| `boost_db` / `music_boost_db` | `6` / `0` | make-up gain for Spotify / your files, with a peak limiter (-24..18) |
| `volume` | `100` | the station's level (0..100) |
| `music` | `1` | your music folders as more inputs |
| `radio_dir` | `/data/radio305/music` | where your music is |
| `online_covers` / `cover_source` | `0` / `deezer` | look up covers for local songs without one (`deezer` or `musicbrainz`) |

Every key, its default and range: [docs/CONFIGURATION.md](docs/CONFIGURATION.md), which also covers `slx.conf`, network access and the optional wheel-hint file.

An optional `/data/radio305/gta6-sigs.txt` supplies a table for another build; see [game signatures](docs/BUILDING.md#game-signatures). Individual payloads in `/data/radio305/launcher/payloads/` override the bundled copies.

## Troubleshooting

Logs over FTP: `/data/radio305/radio305.log` (older output in `.log.1`), `/data/soloist/slx.log`, and `/data/radio305/launcher/launch.log`.

| Symptom | Look for / try |
|---|---|
| The station isn't on the wheel | Try getting into a vehicle; `native: not installed yet: …` explains what the radio is waiting for. For `no signature table fits this game version`, check your game version and [game signatures](docs/BUILDING.md#game-signatures). For `signature value '…' missing`, remove the outdated `gta6-sigs.txt` to try the built-in table. Another mod already managing the station can also prevent it from loading. |
| Station there, no sound | Check that the station is tuned (`native: off air` means it isn't) and the right input is selected. For local music, check the folder and file formats. For Spotify, check that the app is playing on Radio 305 and look for `now playing` in the radio log. |
| The phone hangs on "connecting", or the console stops being the active device | Force-stop the Spotify app on the phone and pick the console again. |
| The phone doesn't see the console | Soloist runs (`slx.log`), and the phone is on the same network. |
| No album art | The radio log's `dns:` line names the DNS server in use (set `dns=` to your router's address if it found none). `http:` / `soloist: cover …` lines name the failing host: allow it ([network access](docs/CONFIGURATION.md#network-access)). |
| L2/R2 do nothing | The wheel must be open on our station (`radio wheel open on our station` in the log). |
| Crackles or gaps | Check the radio log's `5 s:` summary for underruns. |
| The game shows Thrillbilly's own name/icon after a crash | Start the radio again in the same game session: it finds its saved state in the game and puts everything right; a game restart resets it anyway. |

## Building from source

Set up the [PS5 payload SDK v0.50, LLVM and PulseAudio headers](docs/BUILDING.md#ps5-build) first.

```sh
scripts/fetch-mbedtls.sh                  # HTTPS album art
scripts/fetch-ca-bundle.sh                # CA certificates for Soloist and HTTPS album art
scripts/build-ps5.sh                      # builds radio305-core.elf
port/slx/build-ps5.sh                     # dist/soloist-ps5/slx.elf
tools/sr-launch/build-ps5.sh              # builds radio305.elf (embeds the two above)
```

See [Building and testing](docs/BUILDING.md) for SDK setup, host tests, game signatures and reproducible builds.

## Future inputs

The engine doesn't care where the audio comes from. An input only has to deliver 48 kHz stereo PCM, the current title, artist and cover, and handle next / previous / pause; the station, wheel text, artwork, L2/R2 controls and the game's mixer are shared. Today's inputs are Spotify (through Soloist) and local folders (console and USB).

Candidates, roughly in order of how practical they are on the console:

| Input | Notes |
|---|---|
| Internet radio (Icecast / SHOUTcast streams) | Plain HTTP(S) streams with ICY song titles; the most direct next step. |
| Self-hosted music servers (Jellyfin, Navidrome / Subsonic, Plex) | Your own library over the network, with their documented APIs. |
| Other streaming services (Deezer, Tidal, Apple Music, YouTube Music, ...) | Only where the service offers an official client or SDK that can run on the console and its terms allow it. None is planned yet. |

Nothing here is promised or scheduled. Inputs live in `src/source/` (see `Controllable`, `MetadataSink` and the Spotify and folder inputs); contributions are welcome, see [CONTRIBUTING.md](CONTRIBUTING.md).

## Status and limitations

- Rest mode (suspend/resume with the game running) hasn't been tested.
- Soloist builds expire. Check `slx.log` for `client expires in N days`; replace `/data/soloist/soloist` with a current Linux x86-64 build when needed. Newer versions may require loader changes.
- Music files have no per-song loudness levelling.
- `radio_station=vault` (The Vault Radio) is unproven.

## Contributing

See [CONTRIBUTING.md](CONTRIBUTING.md).

## Credits and licenses

Original project code is licensed under [GPL-3.0-or-later](LICENSE). Components with their own licenses are listed in [THIRD_PARTY.md](THIRD_PARTY.md) and [src/third_party/PROVENANCE.md](src/third_party/PROVENANCE.md).

- **VI-Patch** by ZiZc3 and contributors: the first Custom station for GTA VI. Its behaviour pointed the way for the station unlock, the wheel label refresh and the folder system. It is used for leads only; **no VI-Patch code is used** in this project (the vendored decoder files are upstream public-domain libraries; see [THIRD_PARTY.md](THIRD_PARTY.md)).
- **mackron/dr_libs** (dr_mp3, dr_flac, dr_wav) and **nothings/stb** (stb_vorbis, stb_image), public domain.
- **nlohmann/json** (MIT), **Mbed TLS** (Apache-2.0 or GPL-2.0-or-later).
- **ps5-payload-sdk** (John Törnblom and contributors), elfldr, kstuff.

Spotify Soloist is a separate product. It is not bundled and this license does not cover it.

## Disclaimer

This is a personal, educational project. It is not affiliated with or endorsed by Rockstar Games, Take-Two Interactive, Spotify or Sony. All trademarks belong to their respective owners. It contains no game assets and no Spotify software. You need your own copy of the game and, if you use Spotify, your own account. You are responsible for following the applicable terms.
