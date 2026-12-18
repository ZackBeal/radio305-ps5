<p align="center">
  <img src="docs/images/banner.svg" alt="Radio 305 on a neon-lit cassette car stereo" width="1200">
</p>

# Radio 305

**Your music on the GTA VI radio wheel.**

Play Spotify through your own Soloist client, your music folders or USB drives, or anything cast from AirPlay or DLNA, on a custom GTA VI station named for Miami's area code.

> **Tested with: PS5 firmware 4.03, GTA VI PPSA38500 01.002.001.** Other firmware or game versions may not work.
>
> **Pre-release: 1.1.0-alpha.1**, from the `alpha` branch. It adds AirPlay 1, DLNA and an in-game Settings section. See the [changelog](CHANGELOG.md).

## What makes it different

- **Native playback.** Audio runs on the console and goes through GTA VI's own radio mixer, so the game's spatial audio, ducking and pause still apply. No PC is needed to play.
- **Phone and PC inputs.** AirPlay 1 and DLNA run inside the core payload, so they work without Soloist or Spotify.
- **On the wheel.** The hidden Thrillbilly station shows the active input's name, live song text and album art on its wheel icon. L2 and R2 skip; L2 + R2 switches input.
- **Album art for every track.** Spotify's cover follows each song. Local songs use their embedded cover, then the folder's picture, then (opt-in) one fetched automatically from Deezer or MusicBrainz and cached. A bare folder of MP3s still gets artwork.
- **Checked against the running game.** The payload validates its built-in signature table live, and requires live checks on custom tables by default. It never stops the game or attaches a debugger (`ptrace`).
- **No code caves.** Nothing is written into padding in the game's code. The payload maps its own memory block in the game and runs from there. It changes one pointer in the radio's player table and an 8-byte jump at the entry of each function it hooks (the now-playing function, and two for the Settings rows), all undone on exit. A one-shot bootstrap creates the block from an unused data gap, which is wiped right after.
- **Clean shutdown.** On normal exit it restores the station, artwork, Settings rows and mixer hook it owns. If another mod hooks the same now-playing function, it steps aside. Coexistence with frame generation has been tested.
- **Settings in the game.** Pause > Settings > Audio has a Radio 305 section for volumes, gains, inputs, covers and wheel options. Changes apply at once and are saved to `config.txt`.

<p align="center">
  <img src="docs/images/wheel.gif" alt="The radio wheel open on Radio 305: R2 skips through Spotify songs, the title, artist and album art update live, then L2+R2 switches to the Local input" width="640">
</p>

## Install

**You need** a PS5 running homebrew, with **kstuff** and **elfldr** listening on port 9021 (Payload Manager and the usual autoloaders start elfldr), and GTA VI 01.002.001. Never let the console update its firmware. Local music, AirPlay and DLNA need nothing else.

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

Put songs (MP3, FLAC, WAV, Ogg) in `/data/radio305/music/` over FTP, or in a `radio/` folder on a USB drive. In the game, open the radio wheel and pick the last station. **L2 + R2** switches inputs, **R2 / L2** skip. AirPlay and DLNA appear as inputs once you turn them on (see below).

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

AirPlay and DLNA are off by default. Turn them on with `airplay=1` or `dlna=1` in `config.txt`, or with **AirPlay Input** and **DLNA Input** in the in-game Settings section. While off, they open no sockets and start no threads. While on, they run inside `radio305-core.elf`, so they need no Soloist, slx or Spotify account.

- **AirPlay 1 (RAOP).** The console appears as **Radio 305** (change it with `airplay_name`) in the AirPlay list of an iPhone, iPad or Mac on the same network. Audio plays on the station through the AirPlay input, with the track's title, artist and artwork. On iOS and macOS senders, L2 and R2 skip the track on the sender too (DACP), and L2 + R2 pauses or resumes the sender when you switch inputs.
- **DLNA.** The console is a DLNA MediaRenderer named **Radio 305** (change it with `dlna_name`). A DLNA app on your network casts MP3, WAV (PCM or float) and raw L16 to it, and that app is the remote.
- The phone's volume slider doesn't change the level, as with Spotify Connect. Set **Radio Volume** and **AirPlay Gain (dB)** on the console instead.

### Stop, restart, update

- After a console reboot, load `radio305.elf` again (or let Autoload do it).
- To stop, upload an empty file named `quit`. `/data/radio305/quit` stops the radio and restores the station, `/data/soloist/quit` stops Soloist, and `/data/radio305/launcher/quit` stops only the watchdog.
- To update, stop the watchdog first, then the radio and Soloist. Wait for them to exit before loading the new `radio305.elf`. The launcher migrates an old `/data/spotify-radio` folder if `/data/radio305` does not yet exist and the old radio is stopped.

## Network access

Local music works offline by default. Spotify, and opt-in cover lookup for local songs, need outbound internet access. AirPlay and DLNA only use your local network. `dns=auto` and `SLX_DNS=auto` use the console's DNS settings. See [network access](docs/CONFIGURATION.md#network-access) for the full outbound table and firewall setup.

## In the game

The station is **Thrillbilly Mud Club Radio**, a station the game hides. The payload puts it on the wheel (last place), renames it after the input that's playing and shows the song under it. The takeover replaces the station everywhere in the game, including its in-world speakers.

| With the radio wheel open on the station | Does |
|---|---|
| **R2** (tap) | Next song |
| **L2** (tap) | Previous song. On Spotify, after the first few seconds, it goes back to the start of the song instead. |
| **L2 + R2** together | Next input: Spotify → your music folders → DLNA → AirPlay → Spotify (inputs that are off and empty folders are skipped) |

- **Taps fire on release.** A trigger already held when the wheel opens, or held longer than 1.5 s, never skips.
- **Inputs:** Spotify, then the songs directly in `/data/radio305/music` (shown as “Local”), then one input per subfolder there and in `radio/` on USB drives, then DLNA and AirPlay while they're on. Local files can be MP3, FLAC, WAV or Ogg Vorbis. Leaving Spotify pauses it; coming back resumes it. The last input is remembered. Folder names, covers, shuffle and tags are in [optional files](docs/CONFIGURATION.md#optional-files).
- **Album art:** Spotify's cover follows each track on the wheel icon. Local songs use their embedded cover, then their folder's picture, then (opt-in) one looked up online, then a plain “no artwork” picture. AirPlay shows the artwork the sender provides.
- **Settings:** Pause > Settings > Audio has a **Radio 305** section with up to 12 rows. See [the Settings menu](docs/CONFIGURATION.md#in-game-settings-menu).

## How it works

![Radio 305 audio flow: radio305.elf starts slx.elf and radio305-core.elf; Spotify via Soloist (optional), local music from console folders or USB, AirPlay 1 over RTSP + mDNS, and DLNA over SSDP + HTTP all feed the core, which plays through the GTA VI radio mixer on the hidden station. Planned inputs such as YouTube and internet radio sit alongside them.](docs/audio-flow.svg)

`radio305.elf` carries the two other payloads and starts them. `slx.elf` runs Spotify's own Soloist client, unmodified. `radio305-core.elf` plays every input through the game's radio. AirPlay and DLNA run inside `radio305-core.elf`, so they don't start `slx.elf`. See [Architecture](docs/ARCHITECTURE.md) for the details.

## Configuration

Radio settings (including AirPlay, DLNA and the in-game Settings section), `slx.conf` and optional files are in [Configuration](docs/CONFIGURATION.md). To start from a commented file, use the [example config](examples/radio305.config.txt). [Architecture](docs/ARCHITECTURE.md) covers the components and audio flow.

## Troubleshooting

Logs over FTP: `/data/radio305/radio305.log` (older output in `.log.1`), `/data/soloist/slx.log`, and `/data/radio305/launcher/launch.log`. `/data/radio305/health.txt` is a small status file rewritten every 60 seconds (`soloist=` and `stalls=` show Soloist's state); attach it to an issue instead of the full logs. It leaves out song titles unless `health_tracks=1`. Set `log_level=debug` for more detail.

| Symptom | Look for / try |
|---|---|
| The station isn't on the wheel | Get into a vehicle first. Look for `native: not installed yet: …` in the radio log. If the game version doesn't match, check your [game signatures](docs/BUILDING.md#game-signatures). |
| Station there, no sound | Tune to the station and check the selected input. For Spotify, check that the app is playing on Radio 305. |
| The phone hangs on "connecting", or the console stops being the active device | Force-stop the Spotify app on the phone and pick the console again. |
| The phone doesn't see the console | Check that Soloist is running (`slx.log`, and `soloist=` in `health.txt`) and that the phone and console are on the same network. If Soloist's WebSocket stays silent for three consecutive stalls after it has answered once, the radio writes `/data/soloist/hang`; the launcher validates its identity and, within a per-window kill budget, SIGKILLs it and restarts. The `hang:` lines in `launch.log` record the decision. |
| The phone or app doesn't see AirPlay or DLNA | Look for `airplay:` or `dlna:` in `radio305.log` (for example, a port that is already in use). Both need the same local network as the sender. |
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
- 1.1.0-alpha.1 is a pre-release on the `alpha` branch. AirPlay, DLNA and the Settings section are live-tested on one console.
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
