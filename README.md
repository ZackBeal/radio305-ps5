# PS5 Spotify Radio

Spotify inside GTA VI's radio, on a PS5 running homebrew. Tune to one station on the radio wheel and you hear your own Spotify through the game's own radio mixer (3D positioning, ducking, pause). The wheel shows the song, the artist and the album art, L2/R2 skip, and you control playback from the Spotify app on your phone like any Spotify Connect speaker. Your own music folders work as extra inputs on the same station. Everything runs on the console: no PC and no other game mod is needed.

> **Status: private draft.** Tested on one console (firmware 4.03) with GTA VI `PPSA38500` v01.002.001 only. See [Status and limitations](#status-and-limitations).

![Audio flow: the Spotify app controls Soloist on the PS5 through Spotify Connect; Soloist's audio goes to spotify-radio.elf over TCP, its track info and controls over a local WebSocket; local music folders are an optional second input; spotify-radio.elf puts its own mixer into the game and plays on a hidden station it unlocks.](docs/audio-flow.svg)

## Features

- **Spotify Connect speaker.** Play, pause, seek and choose music from the Spotify app (Premium account required); the console shows up as a Connect device.
- **Plays through the game's radio.** Audio goes into the game's wave player for the station, so the game's own spatialisation, ducking and pause behaviour apply.
- **Song info and album art on the radio wheel.** Title and artist under the station name; the cover is drawn on the station's wheel icon.
- **Wheel controls.** Skip and previous with R2 / L2, switch input with both.
- **Your own music as more inputs.** MP3, FLAC, WAV and Ogg Vorbis files from folders on the console or on USB; one input per folder.
- **Honest idle states.** When Spotify has nothing to play, the station says why ("Starting...", "Offline", "Not signed in", "Nothing playing").
- **Optional online covers** for local songs without artwork (off by default; Deezer or MusicBrainz).
- **Leaves the game as it found it.** Everything the payload changes in the game is put back when it exits.

## How it works

Three payloads run on the console:

| Part | What it is |
|---|---|
| **Soloist** + `slx.elf` ([`port/slx`](port/slx)) | Spotify's official Linux client, unmodified, loaded by our own Linux-binary loader. A built-in fake libpulse hands its audio to the radio payload over local TCP (48 kHz, 16-bit stereo). |
| **`spotify-radio.elf`** ([`src`](src)) | Takes the audio and Soloist's local WebSocket API (song, cover, skip), plays your music folders, and does the game side: a small mixer placed in the game's radio wave player, the station's unlock, name and song text, the wheel icon and the wheel input. |
| **`sr-launch.elf`** ([`tools/sr-launch`](tools/sr-launch)) | Starts the other two in order, then watches them and restarts a crashed one. |

Game addresses come from signatures resolved on a PC (the game's code is execute-only on the console), so the project is tied to the game version the signature file was made for. The game is never stopped or debugged while it runs. Details: [docs/ARCHITECTURE.md](docs/ARCHITECTURE.md); every reverse-engineering finding: [docs/gta6-radio-re.md](docs/gta6-radio-re.md).

## Requirements

- A PS5 running homebrew with **elfldr** (listening on port 9021) and **kstuff**, and an **FTP server** to copy files over. Never let the console update its firmware.
- GTA VI **PPSA38500 v01.002.001**. Another version needs a new `gta6-sigs.txt` (see [Building](docs/BUILDING.md)).
- A **Spotify Premium** account, Spotify's **Soloist v2.0.0** for Linux x86-64 and your own Soloist API key. These are not included; see below.
- To build from source: CMake, a C++17 compiler, the [PS5 payload SDK](https://github.com/ps5-payload-dev/sdk) v0.50 and the system LLVM. Or use the prebuilt payloads from a release/CI run, if one exists.

### What you supply for Spotify playback

- Obtain your own **Linux x86-64 Soloist binary** from [Spotify's official downloads page](https://developer.spotify.com/documentation/soloist/reference/downloads-and-updates). Spotify prohibits redistribution of its Soloist archives and binaries; neither is included in this repository or its build artifacts.
- Use your own **Spotify Premium account** and generate your own [Soloist API key](https://developer.spotify.com/documentation/soloist/concepts/authentication). Pair Soloist using your Spotify app. Keep your API key and saved pairing data private; do not commit or share them.
- Supply a **TLS CA bundle** for Soloist (`ca-bundle.pem` beside the executable). The radio payload uses the same bundle for HTTPS album art.

### Spotify support and terms

[Spotify's Soloist documentation](https://developer.spotify.com/documentation/soloist) lists Linux, Apple Silicon Mac and x86-64 Windows. It does not list PS5. This project runs the Linux client through an unofficial compatibility layer, and Spotify's documentation does not confirm permission for that setup.

Soloist's documentation links to Spotify's [Terms and Conditions of Use](https://www.spotify.com/legal/end-user-agreement/), which grant personal, non-commercial use. Spotify's [developer compliance guidance](https://developer.spotify.com/compliance-tips) also identifies game integrations and mixing Spotify content with other audio as disallowed uses. A Premium account and a personal API key do not establish permission to route Spotify into GTA's mixer. Spotify approval for this integration has not been established. Use at your own risk.

## Install and quick start

You send **one** payload, `ps5-spotify-radio.elf`. It carries the radio payload, the Soloist loader (`slx.elf`), the default configs and a CA bundle. On its first run it creates `/data/sr`, `/data/spotify-radio` (with `music/`) and `/data/soloist`, and writes the default `config.txt` and `slx.conf`. Files that already exist are never overwritten, so edit them afterwards as you like. The game addresses for GTA VI 01.002.001 are built in, and checked against the running game before use; another game version needs a `gta6-sigs.txt` (see [Building](docs/BUILDING.md#game-signatures)).

Copy over FTP before the first run:

| Put | At |
|---|---|
| your own Soloist binary, named `soloist` (never shipped with this project) | `/data/soloist/soloist` |
| your music (optional) | `/data/spotify-radio/music/` (the default `radio_dir`; a `/data/vi-patch/radio/` from older setups is still scanned), and/or `radio/` on a USB drive |

Then:

1. Load homebrew on the console, start GTA VI.
2. Once: put your [Soloist API key](https://developer.spotify.com/documentation/soloist/concepts/authentication) in a text file and upload it as `/data/soloist/api-key.txt`. At the next launch Soloist saves it in its data folder (`soloist setup-api-key`), the file is deleted, and a notification confirms it. Pairing needs no extra step: the first time you pick the console in the Spotify app, Soloist logs in and remembers it.
3. Send `ps5-spotify-radio.elf` to elfldr (`cat ps5-spotify-radio.elf > /dev/tcp/<console-ip>/9021`). The radio payload waits for the game's radio and installs itself, so there is no order to keep between the game and the payloads. Without `/data/soloist/soloist` the radio still runs (your music only) and a notification says where Soloist goes.
4. In the Spotify app on your phone, pick the console's Connect device (named by `-n` in `slx.conf`, `PS5 Radio` in the example) and play something.
5. In the game, open the radio wheel: the station is the last entry.

**Stop** a part by creating its `quit` file (an empty upload over FTP is enough):

| File | Stops |
|---|---|
| `/data/spotify-radio/quit` | the radio payload: restores the station and the game's mixer, then exits |
| `/data/soloist/quit` | Soloist's loader |
| `/data/sr/quit` | the watchdog only (the payloads keep running) |

After a console reboot, load homebrew again and resend `ps5-spotify-radio.elf`.

## In the game

The station is **Thrillbilly Mud Club Radio**, a station the game hides: the payload puts it on the wheel (last place), renames it after the input that's playing and shows the song under it. The station is replaced everywhere in the game, including its in-world speakers.

| With the radio wheel open on the station | Does |
|---|---|
| **R2** (tap) | next song |
| **L2** (tap) | previous song (Spotify: after the first few seconds, back to the song's start) |
| **L2 + R2** together | next input: Spotify → your music folders → Spotify (empty folders are skipped) |

- Taps fire on release, about 40 ms after you let go, and every quick tap counts. A trigger already held when the wheel opens, or held longer than 1.5 s, never skips.
- **Inputs:** Spotify, then the songs right in `radio_dir` (shown as "Local"), then one input per subfolder there and in `radio/` on USB. A folder's `station.txt` names it, `cover.png` / `cover.jpg` is its picture; a `radio.txt` in `radio_dir` sets `shuffle=0|1` and `tags=0|1`. Leaving Spotify pauses it, coming back resumes it. The last input is remembered.
- **Album art:** Spotify's cover follows each track on the wheel icon. Local songs use their embedded cover, then their folder's picture, then (opt-in) one looked up online, then a plain "no artwork" picture.
- **Volume:** Spotify gets +6 dB with a peak limiter so it matches GTA's stations. The Spotify app's volume slider is ignored (`SR_PULSE_VOLUME=fixed` in `slx.conf`).
- **On foot:** the game decides. When it keeps the car's radio alive (it depends on how you leave the car), the station keeps playing.

## Configuration

`/data/spotify-radio/config.txt` holds `key=value` lines. [`examples/spotify-radio.config.txt`](examples/spotify-radio.config.txt) is a working starting point. The settings you are most likely to change:

| Key | Default | Meaning |
|---|---|---|
| `dns` | (empty) | your router's address: needed for album art over the network (the payload has no resolver of its own) |
| `boost_db` / `music_boost_db` | `6` / `0` | make-up gain for Spotify / your files, with a peak limiter (-24..18) |
| `volume` | `100` | the station's level (0..100) |
| `music` | `1` | your music folders as more inputs |
| `radio_dir` | `/data/spotify-radio/music` | where your music is |
| `online_covers` / `cover_source` | `0` / `deezer` | look up covers for local songs without one (`deezer` or `musicbrainz`) |

Every key, its default and range: [docs/CONFIGURATION.md](docs/CONFIGURATION.md), which also covers `slx.conf`, network access and the optional wheel-hint file.

## Troubleshooting

Logs (read them over FTP): `/data/spotify-radio/spotify-radio.log` (the radio; the previous run, or the older part of a long one, as `.log.1`), `/data/soloist/slx.log` (Soloist), `/data/sr/launch.log` (the watchdog).

| Symptom | Look for / try |
|---|---|
| The station isn't on the wheel | `native: not installed yet: …` says what it waits for (usually the game's radio, which loads with the first drive). `signature value '…' missing`: `gta6-sigs.txt` is for another game version. `station takeover: …` stood aside: another mod already manages that station. |
| Station there, no sound | `slx.log`: is Soloist paired and playing (`now playing` in the radio log)? Is the phone connected to the console's Connect device? `native: off air` just means the station isn't tuned right now. |
| The phone hangs on "connecting" to the console, or the console stopped being the active device | Force-stop the Spotify app on the phone and pick the console again. (Seen live: the app's own connection state got stuck; restarting Soloist alone didn't help.) |
| The phone doesn't see the console | Soloist runs (`slx.log`), and the phone is on the same network. |
| No album art | The radio log's `dns:` line names the DNS server in use (set `dns=` if it found none). `http:` / `soloist: cover …` lines name the failing host: allow it ([network access](docs/CONFIGURATION.md#network-access)). |
| L2/R2 do nothing | The wheel must be open on our station (`radio wheel open on our station` in the log). |
| Crackles or gaps | The radio log's `5 s:` summary counts underruns; `kernel rw: … via the pipe fallback` should stay 0. |
| The game shows Thrillbilly's own name/icon after a crash | Start the radio again in the same game session: it finds its saved state in the game and puts everything right; a game restart resets it anyway. |

## Building from source

```sh
scripts/fetch-mbedtls.sh                  # pinned mbedTLS 3.6.8, SHA-256 checked (HTTPS album art)
cmake -S . -B build-host && cmake --build build-host && (cd build-host && ctest)
scripts/build-ps5.sh                      # dist/spotify-radio.elf  (needs the PS5 payload SDK)
port/slx/build-ps5.sh                     # dist/soloist-ps5/slx.elf
```

Full instructions (SDK setup, `sr-launch.elf`, game signatures, reproducible builds): [docs/BUILDING.md](docs/BUILDING.md).

## Testing

19 host test suites run with `ctest` (audio pipeline, the in-game mixer executed on the host, station takeover, the song-line emulation, wheel text, icon, covers, HTTP, music folders, the fake libpulse, …). Two of them, the fake-libpulse tests, need the PulseAudio headers and are skipped without them. There are no automated tests against a real console or the game; those are done by hand.

## Project layout

| Path | Contents |
|---|---|
| [`src/`](src) | `spotify-radio.elf`: sources, sinks, audio pipeline, game-side code (`src/game`), art, networking, the fake libpulse (`src/fakepulse`) |
| [`src/game/mixer`, `boot`, `notrack`](src/game) | the small freestanding pieces that run inside the game, prebuilt into headers |
| [`port/slx/`](port/slx) | `slx.elf`, the Linux-binary loader that runs Soloist |
| [`tools/`](tools) | `sr-launch` (watchdog), `sigscan` (host tool for game signatures), `radio-probe` (read-only probe for reverse engineering), helper payloads |
| [`scripts/`](scripts) | build and fetch scripts, plus test helpers (PC bridge, test VM) |
| [`tests/`](tests) | host test suites and their assets |
| [`examples/`](examples) | sample `slx.conf` and `config.txt` |
| [`docs/`](docs) | documentation: start at the [index](docs/README.md) |

## Status and limitations

- One console, one firmware and one game version tested. Rest mode (suspend/resume with the game running) hasn't been tested.
- The Soloist build expires (v2.0.0: 2027-03-06). A newer Soloist may need new shims.
- Music files have no per-song loudness levelling.
- `radio_station=vault` (The Vault Radio) is unproven.
- Measured during play with an earlier build: Soloist ≈ 8% and the radio payload ≈ 7% of one of the 16 hardware threads; about 110 MB of memory, most of it Soloist.
- Spotify's terms and platform restrictions are unresolved; see [Spotify support and terms](#spotify-support-and-terms).

See [CHANGELOG.md](CHANGELOG.md) for history and [docs/RELEASING.md](docs/RELEASING.md) for what is left before this can go public.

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

This is a personal, educational project. It is not affiliated with or endorsed by Rockstar Games, Take-Two Interactive, Spotify or Sony. All trademarks belong to their respective owners. It contains no game assets and no Spotify software. You need your own copy of the game and your own Spotify account, and you are responsible for following their terms.
