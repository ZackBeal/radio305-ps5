<p align="center">
  <img src="docs/images/banner.svg" alt="Radio 305 on a neon-lit cassette car stereo" width="1200">
</p>

# Radio 305

**Your music on the GTA VI radio wheel.**

Play Spotify through your own Soloist client, your music folders or USB drives, or anything cast from AirPlay or DLNA, on a custom GTA VI station named for Miami's area code.

> **Tested with: PS5 firmware 4.03, GTA VI PPSA38500 01.002.001 and PPSA01547 01.003.001.** Other firmware or game versions may not work.
>
> **Pre-release: v1.1.1-alpha.2**, from the `alpha` branch. It adds **experimental, unverified** support for PPSA38500 01.003.x (the game may crash) and builds for firmware 14.23, 14.40 and 14.42, which are untested (a console that will not let the game's code be read runs without the Settings menu). alpha.1 added built-in PPSA01547 01.003.001 support. See the [changelog](CHANGELOG.md).

## What makes it different

- **Native playback.** Audio runs on the console and goes through GTA VI's own radio mixer, so the game's spatial audio, ducking and pause still apply. No PC is needed to play.
- **Four input sources.** Spotify (through your own Soloist client), local music folders and USB drives, AirPlay 1 (RAOP/DACP), and a DLNA MediaRenderer. AirPlay and DLNA run inside `radio305-core.elf` with no Soloist or Spotify needed.
- **On the wheel.** The hidden Thrillbilly station is unlocked using the engine's own station sorting, and its reception is held at 1.0 by an eviction hook so driving across map regions won't evict or retune it (no geofence blip storms). The station shows the active input's name, live song text and album art, with Triangle play/pause, L2/R2 skip, L2 + R2 input switching, and progressive-disclosure button hints.
- **Settings in the game.** Pause > Settings > Audio has a **Radio 305** section with up to 12 live controls for volumes, gains, inputs, covers and wheel behaviour. Changes apply at once and save only the changed keys back to `config.txt`, preserving comments.
- **Album art for every track.** Spotify's cover follows each song. AirPlay and DLNA show the stream's artwork. Local songs use their embedded cover, then the folder's picture, then (opt-in) one fetched from Deezer or MusicBrainz and cached, then a fallback icon. With online covers enabled, even a bare folder of MP3s gets album art; otherwise it uses a plain fallback icon.
- **No code caves, no ptrace.** Nothing is written into padding in the game's code. The payload maps its own memory block from an unused data gap (wiped right after the one-shot bootstrap) and installs minimal owned hooks: the wave-player vtable slot 0, the now-playing function entry, two emitter-eviction vtable slots, and two Settings menu entry points. It validates its built-in signature table live and requires live checks on custom tables by default. It never stops the game or attaches a debugger.
- **Clean shutdown and coexistence.** On exit it restores all owned state, including the station unlock persisted as `TKV2`, within a 5 s shutdown deadline. If another mod hooks the same place, it chains or steps aside. Coexistence with frame generation has been tested.
- **Self-healing supervision.** The launcher monitors heartbeats, catches hung or silent Soloist sessions, and handles slx's planned shadow-sync recycles, so long sessions stay up automatically.

<p align="center">
  <img src="docs/images/wheel.gif" alt="The radio wheel open on Radio 305: R2 skips through Spotify songs, the title, artist and album art update live, then L2+R2 switches to the Local input" width="640">
</p>

## Install

**You need** a PS5 running homebrew, with **kstuff** and **elfldr** listening on port 9021 (Payload Manager and the usual autoloaders start elfldr), and GTA VI PPSA38500 01.002.001 or PPSA01547 01.003.001 (PPSA38500 01.003.x is experimental and unverified). Never let the console update its firmware. Local music, AirPlay and DLNA need nothing else.

### 1. Get `radio305.elf`

Download `radio305.elf` from the [Releases](https://github.com/ZackBeal/radio305-ps5/releases) page. It is the only file you need: it carries the radio, the Soloist loader, the default configs and a CA bundle. To verify it, also download `SHA256SUMS` and run `sha256sum -c SHA256SUMS --ignore-missing`.

### 2. Load it with your payload loader

Use whichever loader you already have. The order relative to the game doesn't matter: Radio 305 waits for the game's radio.

| Loader | How |
|---|---|
| **Payload Manager** | Open its dashboard (its home-screen icon, or `http://<console-ip>:8084` from a phone or PC), import `radio305.elf` (browser upload or USB) and start it. Add it to **Autoload**, after kstuff, to start it on every boot. |
| **Autoloader** (`autoload.txt`) | Copy `radio305.elf` into your autoloader's folder (for example `ps5_autoloader` on a USB drive or in `/data`) and add a line `radio305.elf` after your kernel payload. |
| **Payload sender app** (PC or phone) | Send `radio305.elf` to the console's address, port 9021. |
| **Command line** | `nc -q0 <console-ip> 9021 < radio305.elf`, or for a copy already on the console: `echo file:/data/radio305/radio305.elf \| nc -q0 <console-ip> 9021` (elfldr 0.25 or newer). |

On its first run it creates `/data/radio305` (with `music/`) and `/data/soloist`, and writes default configs without ever overwriting yours.

### 3. Play

Put songs (MP3, FLAC, WAV, Ogg Vorbis) in `/data/radio305/music/` over FTP, or in a `radio/` folder on a USB drive. In the game, open the radio wheel and pick the last station. **Triangle** plays or pauses, **R2 / L2** skip, and **L2 + R2** switches inputs. AirPlay and DLNA appear as inputs once you turn them on (see below).

### Add Spotify (optional)

Needs your own **Spotify Premium** account, **Soloist for Linux x86-64** (tested with v2.0.0) and a **Soloist API key**. No Spotify software is in the release: you supply Soloist and your key.

1. Download the [Linux x86-64 Soloist archive](https://developer.spotify.com/documentation/soloist/reference/downloads-and-updates) and create your [Soloist API key](https://developer.spotify.com/documentation/soloist/concepts/authentication).
2. Over FTP, upload the `soloist` executable to `/data/soloist/soloist` and your key, in a text file, to `/data/soloist/api-key.txt`.
3. Stop Soloist if it is already running (see below), then load `radio305.elf` again. Soloist consumes the key file on startup; the notification confirms the handoff. Check `slx.log` if Spotify doesn't start.
4. In the Spotify app on your phone (same network), pick **PS5 Radio (console)** and play.

<p align="center">
  <img src="docs/images/phone-connect.png" alt="The Spotify app's Connect picker on a phone, playing on the PS5 Radio (console) device" width="420">
</p>

Keep the key and `/data/soloist/data` private.

### Stream from your phone or PC (optional)

AirPlay and DLNA are off by default. Turn them on with `airplay=1` or `dlna=1` in `config.txt`, or with **AirPlay Input** and **DLNA Input** in Pause > Settings > Audio. While off, they open no sockets and start no threads. While on, they run inside `radio305-core.elf`, so they need no Soloist, slx or Spotify account.

- **AirPlay 1 (RAOP + DACP).** The console appears as **Radio 305** (change it with `airplay_name`, port 9206, advertised over mDNS) in the AirPlay list of an iPhone, iPad or Mac on the same network. It plays ALAC or L16 (mono or stereo, 8–192 kHz resampled to 48 kHz) with the track's title, artist, album and cover art (up to 2 MiB). On senders that support DACP (for example iOS and macOS), L2 and R2 skip the track, Triangle pauses or resumes the sender, and switching away via L2 + R2 pauses a playing sender and resumes it on return.
- **DLNA MediaRenderer.** The console is a DLNA MediaRenderer named **Radio 305** (change it with `dlna_name`, port 9205, discovered over SSDP). A DLNA app on your network casts MP3, RIFF/WAVE (16/24-bit PCM or 32-bit float) and raw big-endian L16 over plain HTTP, with DIDL-Lite track metadata and album art (up to 2 MiB). The casting app is the remote: there is no AVTransport skip or seek. Triangle pauses or resumes locally, while a pause started by the casting app must be resumed there.
- The phone's volume slider doesn't change the console's level, as with Spotify Connect (fixed unity digital volume). Use **Radio Volume** and **AirPlay Gain (dB)** on the console instead.

### Stop, restart, update

- After a console reboot, load `radio305.elf` again (or let Autoload do it).
- To stop, upload an empty file named `quit`. `/data/radio305/quit` stops the radio and restores the station, `/data/soloist/quit` stops Soloist, and `/data/radio305/launcher/quit` stops only the watchdog.
- A deliberate stop is recorded so the watchdog won't restart the stopped part. The radio core bounds its clean shutdown at 5 s; slx and the watchdog exit on their quit files.
- To update, stop the watchdog first, then the radio and Soloist. Wait for them to exit before loading the new `radio305.elf`.
- One-time migration: the launcher migrates an old `/data/spotify-radio` folder to `/data/radio305` if `/data/radio305` does not yet exist and the old radio is stopped.

## Network access

Local music works offline by default. Spotify, and opt-in cover lookup for local songs, need outbound internet access. AirPlay and DLNA only use your local network. `dns=auto` and `SLX_DNS=auto` use the console's DNS settings. See [network access](docs/CONFIGURATION.md#network-access) for the full outbound table and firewall setup.

## In the game

The station is **Thrillbilly Mud Club Radio**, a station the game hides. The payload puts it on the wheel (last place), renames it after the input that's playing and shows the song under it. The takeover replaces the station everywhere in the game, including its in-world speakers.

| With the radio wheel open on the station | Does |
|---|---|
| **Triangle** (tap) | Play / Pause: Spotify when a track is loaded, local music, AirPlay (via DACP, or a local hold), and a local pause/resume for DLNA |
| **R2** (tap) | Next song (Spotify, local music, AirPlay with DACP) |
| **L2** (tap) | Previous song. On Spotify, after the first few seconds, it restarts the track instead; AirPlay requires DACP |
| **L2 + R2** together | Next input: Spotify → Local / music folders → DLNA → AirPlay → Spotify (inputs that are off and empty folders are skipped) |

- **Gesture ergonomics.** Taps fire on release (35 ms debounce). A trigger or Triangle already held when the wheel opens, or held longer than 1.5 s, is ignored. Triangle is tracked independently, so it still works while a trigger is held.
- **Wheel button hints.** Four modes: `off`, `minimal`, `auto` (default) and `always`, set in Settings or `config.txt`. Auto starts expanded and collapses to the compact hint once you've used Pause/Skip, opened the wheel a few times, or dwelled for about 6 s, and re-expands when you switch inputs or the available controls change. `/data/radio305/wheel-hint.txt` overrides the hint text live.
- **Inputs and folders.** Spotify, then the songs directly in `/data/radio305/music` (shown as “Local”), then one input per subfolder there and in `radio/` on USB drives (merged across `/data/radio305/music`, USB `/mnt/usb*/radio`, and legacy `/data/vi-patch/radio` if present; up to 16 folders), then DLNA and AirPlay while they're on. Local files can be MP3, FLAC, WAV or Ogg Vorbis. Switching away from Spotify pauses it; coming back resumes it. The last input is remembered. Folder names, covers, shuffle and tags are in [optional files](docs/CONFIGURATION.md#optional-files).
- **Album art.** Spotify's cover follows each track on the wheel icon. Local songs use their embedded cover, then their folder's picture, then (opt-in) one looked up online, then a plain “no artwork” picture. AirPlay and DLNA show the artwork the sender provides.

### In-game Settings menu

With `settings_menu=1` (the default), Pause > Settings > Audio has a **Radio 305** section with up to 12 rows. A changed row applies at once and rewrites only its key in `config.txt` (comments and other keys stay as they are). See [the Settings menu](docs/CONFIGURATION.md#in-game-settings-menu) for exact ranges and persistence details.

| Rows | Controls |
|---|---|
| Radio Volume | 0–100% |
| Spotify Gain (dB), Local Music Gain (dB), AirPlay Gain (dB) | -24 to +18 dB |
| Spotify Input, Local Music Input, DLNA Input, AirPlay Input | On / off (start and stop the receivers live) |
| Online Covers | None / Deezer / MusicBrainz (shown when DNS is available) |
| Wheel Album Art | On / off |
| Wheel Button Hint | Off / Minimal / Auto / Always |
| Live Label Mode | Off / Watch / Active |

## How it works

![Radio 305 audio flow: radio305.elf starts slx.elf and radio305-core.elf; Spotify via Soloist (optional), local music from console folders or USB, AirPlay 1 over RTSP + mDNS, and DLNA over SSDP + HTTP all feed the core, which plays through the GTA VI radio mixer on the hidden station. Planned inputs such as YouTube and internet radio sit alongside them.](docs/audio-flow.svg)

`radio305.elf` carries the two other payloads and starts them. `slx.elf` runs Spotify's own Soloist client, unmodified. `radio305-core.elf` plays every input through the game's radio. AirPlay and DLNA run inside `radio305-core.elf`, so they don't start `slx.elf`. See [Architecture](docs/ARCHITECTURE.md) for the details.

## Configuration

Radio settings (including AirPlay, DLNA and the in-game Settings section), `slx.conf` and optional files are in [Configuration](docs/CONFIGURATION.md). To start from a commented file, use the [example config](examples/radio305.config.txt). [Architecture](docs/ARCHITECTURE.md) covers the components and audio flow.

## Troubleshooting

Logs over FTP:

- `/data/radio305/radio305.log` (rotates to `.log.1` at 4 MiB; the previous run is also kept on restart)
- `/data/soloist/slx.log` (rotates to `.log.1` at 4 MiB, with the previous crash log preserved)
- `/data/radio305/launcher/launch.log` (rotates to `.log.1` at 256 KiB)

`/data/radio305/health.txt` is a small status snapshot rewritten atomically every 60 s (`soloist=` and `stalls=` show Soloist's state); attach it to an issue instead of the full logs. It omits song titles and artists unless `health_tracks=1`. Set `log_level=debug` for more detail.

**Soloist supervision:** the radio detects hung Soloist sessions and auto-recovers. After 3 consecutive WebSocket stalls (15 s ping, 30 s stall) or an audio hang (35 s with no PCM, or 60 s of silent/zero-filled PCM while Spotify is active, playing and unmuted), it publishes an identity-verified `/data/soloist/hang` report; the launcher confirms the process identity, applies its rolling kill budget and restarts Soloist (`hang:` lines in `launch.log`). It also handles slx's shadow-sync planned recycle marker `/data/soloist/shadow-full`.

| Symptom | Look for / try |
|---|---|
| The station isn't on the wheel | Get into a vehicle first. Look for `native: not installed yet: …` in the radio log. If the game version doesn't match, check your [game signatures](docs/BUILDING.md#game-signatures). |
| Station there, no sound | Tune to the station and check the selected input. For Spotify, check that the app is playing on **PS5 Radio (console)** (or your custom `slx.conf` name). |
| Spotify stuck on "connecting" or not visible | Force-stop the Spotify app on the phone and pick the console again. Check that Soloist is running (`slx.log`, and `soloist=` in `health.txt`) and that the phone and console are on the same network. |
| The phone or app doesn't see AirPlay or DLNA | Look for `airplay:` or `dlna:` in `radio305.log` (for example, a port that is already in use). Both need the same local network as the sender, and are off unless enabled. |
| No Radio 305 section in Pause > Settings > Audio | Set `settings_menu=1` and look for `native: settings menu installed` in `radio305.log`. `refused` or `not ready yet` means it isn't there yet or can't be used. |

See [more troubleshooting](docs/CONFIGURATION.md#troubleshooting) for artwork, controls, underruns and recovery after a crash.

## Building from source

Build the core and the Soloist loader with PS5 payload SDK v0.50, LLVM and PulseAudio headers, then bundle them with the launcher. The loader is the [slx-ps5](https://github.com/ZackBeal/slx-ps5) submodule, so clone with `--recursive`. See [Building and testing](docs/BUILDING.md) for commands, host tests and game signatures.

## Future inputs

In progress: **YouTube** and **internet radio**, as more inputs next to Spotify and your music folders. The engine takes any source that delivers PCM audio, so self-hosted music servers could follow. See [Contributing](CONTRIBUTING.md).

## Status and limitations

- Rest mode (suspend and resume with the game running) hasn't been tested.
- Soloist builds expire. Check `slx.log` for `client expires in N days`; replace `/data/soloist/soloist` with a current Linux x86-64 build when needed. Newer versions may require loader changes.
- Music files have no per-song loudness levelling.
- AirPlay is AirPlay 1 (RAOP) only. DLNA plays MP3, WAV (PCM or float) and raw L16.
- `radio_station=vault` (The Vault Radio) is unproven.

## Credits and licenses

Copyright (C) 2026 ZackBeal. Original project code is licensed under [GPL-3.0-or-later](LICENSE). Developed with AI assistance. Components with their own licenses are listed in [THIRD_PARTY.md](THIRD_PARTY.md) and [src/third_party/PROVENANCE.md](src/third_party/PROVENANCE.md).

- **VI-Patch** by ZiZc3 and contributors: the first Custom station for GTA VI. It pointed the way for the station unlock, the wheel label refresh and the folder system. It is used for leads only: **no original VI-Patch code is used** in this project. The public-domain decoder files copied from its tree are the upstream libraries, listed in [src/third_party/PROVENANCE.md](src/third_party/PROVENANCE.md).
- **mackron/dr_libs** (dr_mp3, dr_flac, dr_wav) and **nothings/stb** (stb_vorbis, stb_image), public domain.
- **nlohmann/json** (MIT), **Mbed TLS** (Apache-2.0 or GPL-2.0-or-later).
- **Apple ALAC** reference decoder (Apache-2.0, locally modified) and **shairport-sync** AirPort Express key data (MIT), for AirPlay.
- **ps5-payload-sdk** (John Törnblom and contributors), elfldr, kstuff.

Spotify Soloist is a separate product. It is not bundled and this license does not cover it.

## Disclaimer

This is a personal, educational project. It is not affiliated with or endorsed by Rockstar Games, Take-Two Interactive, Spotify or Sony. AirPlay is a trademark of Apple Inc. All trademarks belong to their respective owners. The payloads contain no game assets or Spotify software. You need your own copy of the game and, if you use Spotify, your own account. You are responsible for following the applicable terms.
