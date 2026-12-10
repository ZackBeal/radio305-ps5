# PS5 Spotify Radio

Spotify inside GTA VI's radio on a PS5 running homebrew. Tune to the station on the radio wheel and you hear your own Spotify, in the car, through the game's own radio mixer (3D, ducking, pause). The wheel shows the song, the artist and the album art. L2/R2 skip, and you control it from the Spotify app on your phone like any Connect speaker. Your own music folders are extra inputs on the same station.

Everything runs on the console: no PC, and no other game mod needed.

![Audio flow: the Spotify app controls Soloist on the PS5 through Spotify Connect; Soloist's audio goes to spotify-radio.elf over TCP, its track info and controls over a local WebSocket; local music folders are an optional second input; spotify-radio.elf puts its own mixer into the game and plays on a hidden station it unlocks.](docs/audio-flow.svg)

> **Status: private draft.** Tested on one console (firmware 4.03) with GTA VI PPSA38500 v01.002.001. Not ready for anyone else yet: see [Before going public](#before-going-public).

## In the game

The station is **Thrillbilly Mud Club Radio**, a station the game hides; the payload puts it on the wheel (last place), renames it after the input that's playing and shows the song under it. Quitting the payload puts it back as it was.

| With the radio wheel open on the station | Does |
|---|---|
| **R2** (tap) | next song |
| **L2** (tap) | previous song (Spotify: after the first few seconds, back to the song's start) |
| **L2 + R2** together | next input: Spotify → your music folders → Spotify (empty folders are skipped) |

- Taps fire on release, about 40 ms after you let go, and every quick tap counts. A trigger already held when the wheel opens (the gas) or held longer than 1.5 s (braking) never skips.
- **Inputs:** Spotify, then the songs right in `/data/vi-patch/radio/` ("Local"), then one input per subfolder there (and in `USB:/radio/`). A folder's `station.txt` names it, `cover.png`/`cover.jpg` is its picture; `radio.txt` sets `shuffle=` and `tags=`. Leaving Spotify pauses it, coming back resumes it. The last input is remembered.
- **When Spotify has nothing to play,** the station says why instead of a blank "Spotify": *Starting...* (Soloist still coming up), *Offline* (Soloist isn't running), *Not signed in*, or *Nothing playing* with the console's device name to pick in the Spotify app. The icon shows a grey speaker then, and the button line drops "Skip". Paused reads *Spotify (paused)* with the song still shown.
- **Album art:** Spotify's cover follows each track on the station's wheel icon. Local songs use their embedded cover, then their folder's picture, then (opt-in, `online_covers=1`) one looked up online, then a plain "no artwork" picture.
- **Phone:** play, pause, seek and pick music in the Spotify app; the console shows up as a Connect device.
- **Volume:** Spotify gets +6 dB with a peak limiter so it matches GTA's stations. The app's volume slider is ignored (`SR_PULSE_VOLUME=fixed`).
- **On foot:** the game decides. When it keeps the car's radio alive (it depends on how you leave the car), the station keeps playing.

## How it works

| Part | What it is |
|---|---|
| `src/` | **spotify-radio.elf**, the radio payload. Takes Soloist's audio (TCP) and track info (WebSocket), plays your music folders, and runs the game side: a small mixer placed in the game's wave player (one 8-byte pointer write, no ptrace, no game thread stopped), the station unlock/name/song text, the wheel triggers and the wheel icon. Everything it changes in the game is put back on exit. Game addresses come from signatures (`src/game/gta6_signatures.hpp`) resolved on a PC (`sigscan`), since the game's code is execute-only on the console. |
| `src/game/mixer/` | The in-game mixer (freestanding C, 1.5 KB): our audio for the station's wave player, one player only, a short fade at every gap, plus the in-game copy of the wheel icon. |
| `port/slx/` | **slx.elf**: loads the unmodified x86-64 Linux Soloist binary into a PS5 payload process: maps and relocates it, gives each thread a glibc-layout TCB, and runs its ~420 libc imports through shims that translate the Linux ABI to the PS5's FreeBSD-based one. `dlopen("libpulse.so.0")` gets the built-in fake libpulse. |
| `src/fakepulse/` | A minimal libpulse that hands Soloist's audio to the radio payload as 48 kHz s16 over TCP, paced in real time. Also builds as a host `.so`. |
| `tools/sr-launch/` | **sr-launch.elf**: the one payload to send after loading homebrew. Starts the radio payload and slx, then stays as a watchdog that restarts a crashed part (with backoff) and leaves a deliberately stopped one alone. |
| `tools/sigscan/` | Host tool: resolves the signatures against the game's eboot and exports `gta6-sigs.txt`. |
| `tools/radio-probe/` | The read-only probe used for the reverse engineering ([`docs/gta6-radio-re.md`](docs/gta6-radio-re.md)). |
| `tests/` | 17 host test suites (audio pipeline, the in-game mixer executed on the host, station takeover, wheel text, icon, covers, HTTP, music folders, the fake libpulse, …). |

Background: [`docs/native-radio-plan.md`](docs/native-radio-plan.md) (the plan), [`docs/gta6-radio-re.md`](docs/gta6-radio-re.md) (every finding with the instruction that proves it), [`docs/original-plan.md`](docs/original-plan.md) (the first design, kept for its reasoning).

## Requirements

- A PS5 running homebrew with **elfldr** (port 9021) and **kstuff**, and an FTP server to copy files.
- GTA VI **PPSA38500 v01.002.001** (another version needs a new `gta6-sigs.txt`; see [Building](#building)).
- **Spotify Soloist v2.0.0** for Linux x86-64 and a **Spotify Premium** account: see below.
- To build: the **PS5 payload SDK v0.50** and the system LLVM; host tests need CMake and a C++17 compiler.

### What you supply for Spotify playback

- Obtain your own **Linux x86-64 Soloist binary** from [Spotify's official downloads page](https://developer.spotify.com/documentation/soloist/reference/downloads-and-updates). Spotify prohibits redistribution of its Soloist archives and binaries; neither is included in this repo or its build artifacts.
- Use your own **Spotify Premium account** and generate your own [Soloist API key](https://developer.spotify.com/documentation/soloist/concepts/authentication). Pair Soloist using your Spotify app. Keep your API key and saved pairing data private; do not commit or share them.
- Supply a **TLS CA bundle** for Soloist (`ca-bundle.pem` beside the executable). The radio payload uses the same bundle for HTTPS album art.

### Spotify support and terms

[Spotify's Soloist documentation](https://developer.spotify.com/documentation/soloist) lists Linux, Apple Silicon Mac, and x86-64 Windows. It does not list PS5. This project runs the Linux client through an unofficial compatibility layer, and Spotify's documentation does not confirm permission for that setup.

Soloist's documentation links to Spotify's [Terms and Conditions of Use](https://www.spotify.com/legal/end-user-agreement/), which grant personal, non-commercial use. Spotify's [developer compliance guidance](https://developer.spotify.com/compliance-tips) also identifies game integrations and mixing Spotify content with other audio as disallowed uses. A Premium account and a personal API key do not establish permission to route Spotify into GTA's mixer. Spotify approval for this integration has not been established.

## Building

```sh
# point at your SDK once (git-ignored):
echo 'PS5_PAYLOAD_SDK=/path/to/ps5-payload-sdk' > .env.local

scripts/fetch-mbedtls.sh    # pinned mbedTLS 3.6.8 (SHA-256 checked) for HTTPS
scripts/build-ps5.sh        # -> dist/spotify-radio.elf
port/slx/build-ps5.sh       # -> dist/soloist-ps5/slx.elf (+ tools)
$PS5_PAYLOAD_SDK/bin/prospero-clang -O2 -o dist/soloist-ps5/sr-launch.elf tools/sr-launch/launch.c -lkernel

# host tests (17 suites; the 2 fake-libpulse ones need the PulseAudio headers) and the sigscan tool
cmake -S . -B build-host && cmake --build build-host && (cd build-host && ctest)
build-host/sigscan /path/to/eboot.bin export > gta6-sigs.txt   # the game's addresses for the console
```

The in-game parts are prebuilt into headers: after changing `src/game/mixer/mixer.c`, `src/game/boot/boot.s` or `src/game/notrack/notrack.s`, run the `build.sh` next to it. Our code builds with `-Wall -Wextra` and no warnings.

## GitHub builds and releases

GitHub Actions runs the host tests and builds the PS5 payloads on pushes to `main` or when you run **Build and release** manually. Download `ps5-payloads` from the workflow run to try a build without making a release.

To publish a release, tag the commit you want to ship and push the tag:

```sh
git tag v0.1.0
git push origin v0.1.0
```

After the tests and builds pass, the release gets `spotify-radio.elf`, `slx.elf`, `slx-sup.elf`, `sr-launch.elf`, and `SHA256SUMS`. Verify downloads with `sha256sum -c SHA256SUMS`. Spotify Soloist is supplied separately.

## Installing

| Put | At |
|---|---|
| Soloist binary + its data/cache dirs, `ca-bundle.pem` | `/data/soloist/` |
| `examples/slx.conf` (edit the DNS server) | `/data/soloist/slx.conf` |
| `examples/spotify-radio.config.txt` (edit `dns=`) | `/data/spotify-radio/config.txt` |
| `gta6-sigs.txt` (from `sigscan … export`) | `/data/sr/gta6-sigs.txt` |
| `spotify-radio.elf`, `slx.elf` | `/data/sr/payloads/` |
| your music (optional) | `/data/vi-patch/radio/` (the folder VI-Patch users already have; or `radio_dir=`), `USB:/radio/` |
| `sr-launch.elf` | send it to elfldr after loading homebrew (`/data/sr/sr-launch.elf` is a handy place) |

Soloist's one-time setup (API key, pairing) is done once with the same loader. Then: load homebrew, start GTA VI, send `sr-launch.elf`. The radio payload waits for the game's radio and installs itself; no order to keep.

**Stop** any part by creating its `quit` file (an empty upload over FTP is enough): `/data/spotify-radio/quit` (restores the station and the game's mixer, then exits), `/data/soloist/quit`, `/data/sr/quit` (the watchdog; the payloads keep running).

## Configuration

`/data/spotify-radio/config.txt`, `key=value` lines; [`examples/spotify-radio.config.txt`](examples/spotify-radio.config.txt) is the setup above, and [`src/config.hpp`](src/config.hpp) documents every key. The ones you're most likely to change:

| Key | Default | |
|---|---|---|
| `dns` | (none) | your router: needed for album art (the payload has no resolver of its own) |
| `boost_db` / `music_boost_db` | `6` / `0` | make-up gain for Spotify / your files, with a peak limiter (-24..18) |
| `volume` | `100` | the station's level (0..100) |
| `music` | `1` | your music folders as more inputs |
| `radio_dir` | `/data/vi-patch/radio` | where your music is |
| `local_name` | `Local` | the input name of the songs right in `radio_dir` |
| `wheel_hint` / `wheel_icon` / `live_label` | `1` | the button line, album art on the icon, instant label updates |
| `online_covers` / `cover_source` | `0` / `deezer` | look up covers for local songs without one (`deezer` or `musicbrainz`) |
| `radio_station` | `thrillbilly` | the hidden station to take over (`vault` is unproven) |

`/data/spotify-radio/wheel-hint.txt` (optional) replaces the button line's text while running: line 1 when there are several inputs, line 2 with one; the game's glyph markup (`~INPUT_SCRIPT_LT~`) works.

## Network access

If the console's internet access is blocked except for what it needs (recommended, so it can't reach Sony's update servers), allow:

| For | Hosts | Port |
|---|---|---|
| Spotify (Soloist: login, audio, album art) | `spotify.com`, `spotifycdn.com`, `spotifycdn.net`, `scdn.co`, `audio-ak-spotify-com.akamaized.net`, `audio4-ak-spotify-com.akamaized.net`, `heads4-ak-spotify-com.akamaized.net` | any (not narrowed down yet) |
| Covers for local songs without one (`online_covers=1`, off by default), `cover_source=deezer` (default) | `api.deezer.com`, `cdn-images.dzcdn.net` | 443 |
| ... or `cover_source=musicbrainz` | `musicbrainz.org`, `coverartarchive.org`, `archive.org` | 443 (the Cover Art Archive also redirects through 80) |

Album art is fetched over HTTPS, checked against `ca_bundle=` (default: Soloist's `/data/soloist/ca-bundle.pem`); without a readable bundle, Spotify's covers fall back to plain HTTP. With `online_covers=1`, the artist and title of each local song without a cover of its own (or in its folder) are sent to the chosen service's search once: Deezer ranks by popularity (for a classic that can be a greatest-hits album), MusicBrainz + the Cover Art Archive are ranked towards the original release. Results are cached in `/data/spotify-radio/cover-cache`, misses included.

Domain-based firewall rules (UniFi and similar) only see names the gateway itself resolves: if the console uses its own DNS server, let that server forward to the gateway.

## Troubleshooting

Logs (FTP): `/data/spotify-radio/spotify-radio.log` (the radio; one older copy as `.log.1`), `/data/soloist/slx.log` (Soloist), `/data/sr/launch.log` (the watchdog).

| Symptom | Look for / try |
|---|---|
| The station isn't on the wheel | `native: not installed yet: …` says what it waits for (usually the game's radio, which loads with the first drive). `signature value '…' missing`: `gta6-sigs.txt` is for another game version. `station takeover: …` stood aside: another mod already manages that station. |
| Station there, no sound | `slx.log`: is Soloist paired and playing (`now playing` in the radio log)? Is the phone connected to the console's Connect device? `native: off air` just means the station isn't tuned right now. |
| The phone doesn't see the console | Soloist runs (`slx.log`), and the phone is on the same network. |
| No album art | `dns=` set? `http:` / `soloist: cover …` lines name the failing host: allow it (Network access). |
| L2/R2 do nothing | The wheel must be open on our station (`radio wheel open on our station` in the log). |
| Crackles or gaps | The radio log's `5 s:` summary counts underruns; `kernel rw: … via the pipe fallback` should stay 0. |
| The game shows Thrillbilly's own name/icon after a crash | Start the radio again in the same game session: it finds its saved state in the game and puts everything right; a game restart resets it anyway. |

## Cost in game

Measured during play (percent of one of the PS5's 16 hardware threads), with an earlier build of the radio payload: Soloist ≈ 8%, radio payload ≈ 7%. Together that's under 1% of the console. About 110 MB of memory, most of it Soloist.

## Known limits

- One console, one firmware and one game version tested. Rest mode (suspend/resume with the game running) hasn't been tested.
- The Soloist build expires (v2.0.0: 2027-03-06). A newer Soloist may need new shims.
- Music files have no per-song loudness levelling.
- `radio_station=vault` (The Vault Radio) is unproven.

## License

Original project code is licensed under [GPL-3.0-or-later](LICENSE). Vendored files retain their own licenses and copyright notices; see [third-party provenance](src/third_party/PROVENANCE.md).

Spotify Soloist is a separate product. It is not bundled and this license does not cover it.

## Before going public

- [ ] Include license notices and make the corresponding source for the PS5 release binaries available, including the pinned SDK source and build scripts.
- [ ] Credit VI-Patch's author for the findings this builds on (its code is not used; see Credits).
- [ ] Decide whether `port/slx` (a general Linux-binary loader) becomes its own repo.
- [x] Review Spotify's Soloist documentation and terms, and document what users must supply.
- [x] Re-scan tracked files and Git history for personal information and credentials.
- [ ] Resolve Spotify's platform and in-game audio restrictions before public distribution.
- [ ] Remove the work email from older commits and review author names before making the history public.

## Credits

- **VI-Patch** by ZiZc3 and contributors: the first Custom station for GTA VI. Its behaviour pointed the way for the station unlock, the wheel label refresh and the folder system; this project's game code is its own.
- **mackron/dr_libs** (dr_mp3, dr_flac, dr_wav) and **nothings/stb** (stb_vorbis, stb_image), public domain: see `src/third_party/PROVENANCE.md`.
- **nlohmann/json** (MIT), **Mbed TLS** (Apache-2.0).
- **ps5-payload-sdk** (John Törnblom and contributors), elfldr, kstuff.
