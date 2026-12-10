# PS5 Spotify Radio

Spotify inside GTA VI's radio on a jailbroken PS5. Pick **Custom** on the radio wheel and you hear your own Spotify, in the car, through the game's own radio mixer (3D, ducking, pause). Song names and album art show on the wheel. R2/L2 skip, and you control it from the Spotify app on your phone like any Connect speaker.

No PC is needed. The Spotify app controls Soloist via Spotify Connect; the playback chain runs on the PS5.

![Audio flow: Soloist and optional local music feed spotify-radio.elf, which supplies VI-Patch’s Custom station in GTA VI. Track info, cover art, and controls use Soloist’s local WebSocket API.](docs/audio-flow.svg)

> **Status: private draft.** Tested on one console (firmware 4.03) with GTA VI PPSA38500 v01.002.001 and VI-Patch v1.9.5. Not ready for anyone else yet: see [Before going public](#before-going-public).

## What's in here

| Path | What it is |
|---|---|
| `port/slx/` | **slx.elf**: loads an unmodified x86-64 Linux ELF (Soloist) into a PS5 payload process: maps and relocates it, gives each thread a glibc-layout TCB, and runs its ~420 libc imports through shims that translate Linux ABI to the PS5's FreeBSD-based one (errno, flags, structs, sockets, signals, epoll/eventfd/timerfd on kqueue, futex on `_umtx_op`, raw `syscall()`, …). `dlopen("libpulse.so.0")` gets the built-in fake libpulse. |
| `src/fakepulse/` | A minimal libpulse (threaded mainloop, context, playback stream) that hands Soloist's audio to the radio payload as 48 kHz s16 over TCP, paced in real time. Also builds as a host `.so` for testing Soloist on Linux. |
| `src/` | **spotify-radio.elf**: the radio payload. Takes over VI-Patch's radio-player role (UDP 9118/9112) and fills its in-game ring. Shows the track and album art on the wheel, turns R2/L2/pause into Soloist commands, and plays your music folders next to Spotify. |
| `tools/sr-launch/` | **sr-launch.elf**: one payload to send after loading homebrew. Starts VI-Patch, the radio payload and slx in order, then stays as a watchdog that restarts a crashed part (with backoff) and leaves a deliberately stopped one alone. |
| `tools/slx-kill/` | Small diagnostics: process list, CPU sampler, crash test. |
| `tools/ps5probe/` | The probes used to map what the PS5 kernel allows a payload (syscalls, ptrace, page sizes). |
| `scripts/` | PS5 build, the FreeBSD test VM, and the PC bridge used before slx existed. |
| `tests/` | Host tests: audio pipeline, VI-Patch sink against a simulated hook, cover art, music folders, fake-libpulse teardown. |
| `docs/original-plan.md` | The first design (cspot inside the payload), kept for its reasoning. |

## How it works in game

- **Custom station:** VI-Patch adds it and hooks the game. This project replaces VI-Patch's stock player with one that plays Spotify.
- **Folders (L3 with the wheel open):** Spotify is folder 0 of VI-Patch's Custom-radio folder system. Your folders in `/data/vi-patch/radio/` (and `USB:/radio/`) follow, with the same rules as VI-Patch's player: `station.txt` names a folder, `cover.png`/`cover.jpg` is its picture, and `radio.txt` `shuffle=`/`tags=` apply. A `radio/Spotify/` folder can hold Spotify's own `station.txt` and `cover.png`. Leaving Spotify pauses it, and coming back resumes it.
- **R2 / L2:** next / previous, on whichever folder is tuned.
- **On foot:** the game decides. When it keeps the car's radio player alive (it depends on how you leave the car), the station keeps playing.
- **Volume:** Spotify gets +6 dB with a peak limiter to match GTA's stations. The app's volume slider is ignored by default (`SR_PULSE_VOLUME=fixed`).

## Requirements

- A PS5 running homebrew with **elfldr** (port 9021) and **kstuff**.
- **VI-Patch v1.9.5** (ZiZc3/VI-Patch) with `Custom radio=1` and `Unlock hidden settings=1`, plus at least one song in `/data/vi-patch/radio/` (VI-Patch needs one to unlock Custom). The game-memory layout in `src/game/vipatch_layout.hpp` is pinned to that version: re-check it on every VI-Patch update.
- **Spotify Soloist v2.0.0** for Linux x86-64 (the build this project was tested with). See [What you supply for Spotify playback](#what-you-supply-for-spotify-playback).
- To build: the **PS5 payload SDK v0.50** and the system LLVM. Host tests need CMake and a C++17 compiler.

### What you supply for Spotify playback

- Obtain your own **Linux x86-64 Soloist binary** from [Spotify's official downloads page](https://developer.spotify.com/documentation/soloist/reference/downloads-and-updates). Spotify prohibits redistribution of its Soloist archives and binaries; neither is included in this repo or its build artifacts.
- Use your own **Spotify Premium account** and generate your own [Soloist API key](https://developer.spotify.com/documentation/soloist/concepts/authentication). Pair Soloist using your Spotify app. Keep your API key and saved pairing data private; do not commit or share them.
- Supply a **TLS CA bundle** for Soloist (`ca-bundle.pem` beside the executable). Supply **VI-Patch** separately and configure it as described above.

### Spotify support and terms

[Spotify's Soloist documentation](https://developer.spotify.com/documentation/soloist) lists Linux, Apple Silicon Mac, and x86-64 Windows. It does not list PS5. This project runs the Linux client through an unofficial compatibility layer, and Spotify's documentation does not confirm permission for that setup.

Soloist's documentation links to Spotify's [Terms and Conditions of Use](https://www.spotify.com/legal/end-user-agreement/), which grant personal, non-commercial use. Spotify's [developer compliance guidance](https://developer.spotify.com/compliance-tips) also identifies game integrations and mixing Spotify content with other audio as disallowed uses. A Premium account and a personal API key do not establish permission to route Spotify into GTA's mixer. Spotify approval for this integration has not been established.

## Building

```sh
# point at your SDK once (git-ignored):
echo 'PS5_PAYLOAD_SDK=/path/to/ps5-payload-sdk' > .env.local

scripts/build-ps5.sh        # -> dist/spotify-radio.elf
port/slx/build-ps5.sh       # -> dist/soloist-ps5/slx.elf (+ tools)
# launcher:
$PS5_PAYLOAD_SDK/bin/prospero-clang -O2 -o dist/soloist-ps5/sr-launch.elf tools/sr-launch/launch.c -lkernel

# host tests
cmake -S . -B build-host && cmake --build build-host && (cd build-host && ctest)
```

## GitHub builds and releases

GitHub Actions runs the host tests and builds the PS5 payloads on pushes to `main` or when you run **Build and release** manually. Download `ps5-payloads` from the workflow run to try a build without making a release.

To publish a release, tag the commit you want to ship and push the tag:

```sh
git tag v0.1.0
git push origin v0.1.0
```

After the tests and builds pass, the release gets `spotify-radio.elf`, `slx.elf`, `slx-sup.elf`, `sr-launch.elf`, and `SHA256SUMS`. Verify downloads with `sha256sum -c SHA256SUMS`. Spotify Soloist and VI-Patch are supplied separately.

## Installing (console paths)

| Put | At |
|---|---|
| Soloist binary + its data/cache dirs, CA bundle | `/data/soloist/` |
| `examples/slx.conf` (edit the DNS server) | `/data/soloist/slx.conf` |
| `examples/spotify-radio.config.txt` (edit `dns=`) | `/data/spotify-radio/config.txt` |
| `vi-patch.elf`, `spotify-radio.elf`, `slx.elf` | `/data/sr/payloads/` |
| `sr-launch.elf` | send it to elfldr after loading homebrew |

Soloist's one-time setup (API key, pairing) is done once with the same loader. Stop any part by creating its `quit` file (`/data/soloist/quit`, `/data/spotify-radio/quit`, `/data/sr/quit` for the watchdog). Logs: `/data/sr/launch.log`, `/data/soloist/slx.log`, `/data/spotify-radio/spotify-radio.log`.

## Network access

If the console's internet access is blocked except for what it needs (recommended, so it can't reach Sony's update servers), allow:

| For | Hosts | Port |
|---|---|---|
| Spotify (Soloist: login, audio, album art) | `spotify.com`, `spotifycdn.com`, `spotifycdn.net`, `scdn.co`, `audio-ak-spotify-com.akamaized.net`, `audio4-ak-spotify-com.akamaized.net`, `heads4-ak-spotify-com.akamaized.net` | any (not narrowed down yet) |
| Covers for local songs without one (`online_covers=1`, off by default), `cover_source=deezer` (default) | `api.deezer.com`, `cdn-images.dzcdn.net` | 443 |
| ... or `cover_source=musicbrainz` | `musicbrainz.org`, `coverartarchive.org`, `archive.org` | 443 (the Cover Art Archive also redirects through 80) |

With `online_covers=1`, the artist and title of each local song without a cover of its own (or in its folder) are sent to the chosen service's search once: Deezer ranks by popularity (for a classic that can be a greatest-hits album), MusicBrainz + the Cover Art Archive are ranked towards the original release. HTTPS, checked against `ca_bundle=` (default: Soloist's `/data/soloist/ca-bundle.pem`). Results are cached in `/data/spotify-radio/cover-cache`, misses included.

Domain-based firewall rules (UniFi and similar) only see names the gateway itself resolves: if the console uses its own DNS server, let that server forward to the gateway.

## Cost in game

Measured during play (percent of one of the PS5's 16 hardware threads): Soloist ≈ 8%, radio payload ≈ 7%, VI-Patch ≈ 5.5%. Together that's under 1% of the console. About 110 MB of memory.

## Known limits

- The Soloist build expires (v2.0.0: 2027-03-06). A newer Soloist may need new shims.
- Music files have no per-song loudness levelling (VI-Patch's player has it).
- One console and one firmware tested.

## License

Original project code is licensed under [GPL-3.0-or-later](LICENSE). Vendored files retain their own licenses and copyright notices; see [third-party provenance](src/third_party/PROVENANCE.md).

Spotify Soloist and VI-Patch are separate projects. They are not bundled and this license does not cover them.

## Before going public

- [ ] Include license notices and make the corresponding source for the PS5 release binaries available, including the pinned SDK source and build scripts.
- [ ] Ask the VI-Patch author: this replaces their player and reads their game-memory layout.
- [ ] Decide whether `port/slx` (a general Linux-binary loader) becomes its own repo.
- [x] Review Spotify's Soloist documentation and terms, and document what users must supply.
- [x] Re-scan tracked files and Git history for personal information and credentials.
- [ ] Resolve Spotify's platform and in-game audio restrictions before public distribution.
- [ ] Remove the work email from older commits and review author names before making the history public.

## Credits

- **VI-Patch** by ZiZc3 and contributors: the Custom station, the game hook, and the folder system this plugs into.
- **mackron/dr_libs** (dr_mp3, dr_flac, dr_wav) and **nothings/stb** (stb_vorbis, stb_image), public domain, taken from VI-Patch's pinned copy: see `src/third_party/PROVENANCE.md`.
- **nlohmann/json** (MIT).
- **ps5-payload-sdk** (John Törnblom and contributors), elfldr, kstuff.
