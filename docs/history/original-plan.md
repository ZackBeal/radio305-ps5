> **History.** This is a design record, not documentation of the current project: see the [README](../../README.md) and [docs index](../README.md). It describes an approach that was abandoned.

# Original design plan (historical)

> Written before the Soloist route existed: the cspot/librespot path described here was abandoned after Spotify refused audio keys to the open-source clients. Kept for the reasoning; see the top-level README for what was built.

A background PS5 payload that shows up as a **Spotify Connect device**, streams with your Premium account, and feeds PCM into a game's custom-radio slot (the VI-Patch slot that Miami YTRadio uses).

> **What's verified and what isn't.** The cspot API was checked against `feelfreelinux/cspot@master`. The VI-Patch interface was read from its source (§3) and tested on the host against a simulation of its hook, not yet on a console.

---

## 1. Feasibility & architecture

### The suspension problem is about *apps*, not *payloads*
Spot5 and Spotless run as **title apps**, so ShellCore suspends them when a game takes the foreground. An ELF loaded through `elfldr` is a separate process outside the app lifecycle, so it keeps running. **That means A and B both avoid suspension, as long as the Spotify client is a payload.** B only fails when the source is a suspended app.

| | **A: cspot inside the payload** | **B: librespot-ps5 daemon + IPC** |
|---|---|---|
| Processes | 1 | 2 (daemon + bridge, or daemon + hook) |
| Language/toolchain | C++. Fits `ps5-payload-sdk` clang | Rust cross-compiled to a FreeBSD-like target with the SDK's libc, which is painful to rebuild yourself |
| Decode | Built in (Ogg Vorbis via bell's tremor). **No FFmpeg needed** | Built in. You get PCM or a file |
| Backpressure | Direct: the data callback returns 0 and the decoder stalls | Through a pipe or socket. File output has none, so the file grows or wraps |
| Track-boundary/flush sync | Exact (FLUSH/SEEK events in-process) | You have to rebuild it across the IPC boundary |
| Protocol churn | You update cspot, which lags librespot | librespot gets fixed first, but you depend on someone's PS5 port |
| Time to first sound | Medium | Fast **if** librespot-ps5 already exposes a pipe or socket |

**Recommendation: A, one payload.** It has fewer moving parts and gives exact backpressure and flush semantics, which is what keeps audio glitch-free across pause menus and skips. Use **B only as a prototype** if librespot-ps5 already emits raw PCM on a pipe or socket. Because of the sink/source split, that's a source swap and the game side stays the same.

FFmpeg/OpenSSL/curl: Spotify serves Ogg Vorbis (96/160/320 kbps) to librespot-style clients. cspot decodes it and does its own crypto (mbedTLS via bell). You only need curl+TLS for album art, or for the Web API if you add it.

### Layers
```
 phone Spotify app ──Connect──▶ ┌────────────────── spotify-radio.elf ──────────────────┐
                                │ SpotifySession (cspot)                                 │
 Spotify AP / spclient / CDN ◀─▶│   └─ TrackPlayer data cb (44.1k s16) ─▶ PcmPipeline    │
                                │        resample→48k, SPSC ring, flush gate, stats      │
                                │                                   │ pull()             │
                                │   PcmSink:  TcpDebugSink | VipatchSink | (librespot B) │
                                │   MetadataSink: toast | VI-Patch HUD                   │
                                └───────────────────────────────────┼────────────────────┘
                                                                    ▼
                                             game radio voice (engine mixer: 3D, ducking, pause)
```

### Risks
- **Spotify ToS / account risk.** Third-party streaming clients break the ToS, and accounts using librespot-family clients have occasionally been flagged. Keep decrypted audio in RAM only (no disk cache), use one device, and don't redistribute.
- **Protocol drift.** Spotify removed password login for these clients in 2024 and periodically changes AP/spclient behaviour. Pin a cspot commit, and watch librespot's issue tracker as an early warning.

---

## 2. Authentication & API constraints

There are **three separate planes**. Mixing them up is the usual mistake:

| Plane | What it's for | Auth |
|---|---|---|
| **Access Point (AP)**: TCP, Shannon-encrypted, Mercury/Hermes messaging | Session login, Connect (Spirc) state, track metadata, AES audio keys | Reusable credentials blob (from Zeroconf or OAuth) |
| **spclient / storage-resolve + CDN** | Resolves file IDs to CDN URLs. Fetches **encrypted** Ogg chunks | AP session token |
| **Web API** (`api.spotify.com`) | Search, playlists, Player API control, user library | OAuth bearer from *your* developer app |

**The Web API never serves audio.** Your developer Client ID only reaches the third plane. The audio path (planes 1–2) is what cspot/librespot implement.

### Recommended flow: Zeroconf first, stored credentials after
1. On first boot there's no `/data/spotify-radio/credentials.json`, so the payload advertises `_spotify-connect._tcp` over mDNS and serves `GET/POST /spotify_info` on port 7864. This is already implemented in `src/spotify/spotify_session.cpp`.
2. Open Spotify on your phone and pick the **"PS5 Radio"** device. The app POSTs an encrypted blob, and cspot logs in to the AP.
3. `ctx->getCredentialsJson()` (reusable credentials, not your password) is written atomically with mode 0600. Later boots log in with no phone needed.
4. If auth fails with stored creds, the file is deleted and the next attempt falls back to Zeroconf.

This avoids needing a Client ID that the AP will accept. librespot's OAuth flow uses Spotify's own desktop client ID to get a `streaming`-scoped token. I would **not** expect a token from your personal developer app to work for AP login.

**Zeroconf fallback:** the PS5 OS may already own UDP 5353, and if so the phone won't see the device. In that case, run `librespot` on a PC once (Zeroconf or `--enable-oauth`), take the reusable credentials it caches, convert them to cspot's `loadJson` format (username + auth type + base64 auth data), and FTP the file to `/data/spotify-radio/credentials.json`.

### Optional: Web API with PKCE (Phase 5)
This is for queueing or picking a "station" from the companion web UI. Host it on **port 9202** to avoid colliding with YTRadio's 9201. Spotify now requires HTTPS redirect URIs or loopback IP literals (`http://127.0.0.1:PORT/cb`). Loopback means *the browser's* device, so the practical flow is: authorize in a browser, let the redirect fail, then paste the `code` from the address bar into the web UI, which does the PKCE exchange. Development-mode apps are also restricted (allow-listed users, and several endpoints like recommendations are unavailable to new apps), so check the current dashboard limits before designing around any endpoint.

---

## 3. Game audio injection & metadata

**The contract is now known.** It was read from [ZiZc3/VI-Patch](https://github.com/ZiZc3/VI-Patch) @ `64766a7` (v1.9.5). All constants are in `src/game/vipatch_layout.hpp`.

### How VI-Patch's Custom radio works
VI-Patch is split into three pieces. **We replace only the player.**

| Piece | Job | Ours? |
|---|---|---|
| `vi-patch.elf` | Hooks slot 0 of the game's wave-player vtable (`ri.c`). Unlocks a hidden station as "Custom". Builds the wheel label. Reads the pad (R2/L2 on the wheel, L3+←/→) | **Keep.** Load it with `Custom radio=1` |
| hook in game (`ri.c`) | Every mixer tick, if the wave player belongs to the target station, overwrites its channel buffers with 256 frames from a ring in game memory | Keep |
| `vi-radio.elf` (player) | Decodes local files, fills the ring with process-memory writes, and answers VI-Patch on UDP 9112 | **Replaced by `spotify-radio.elf`** |

This answers the diegetic question: the audio enters **inside the game's own wave player**, so the game's mixer handles car and portable radios, 3D placement, ducking and pause. VI-Patch also has an older "TV path" that injects a `sceAudioOut` service into SceShellUI (UDP 9110). That path is not diegetic, so we don't use it.

### The interface we implement
- **Ring** (`RiState` at RVA `0xE7C6E00`, game base `0x400000`, title `PPSA38500`):
  - Format is s16 stereo, 48 kHz, 65,536 frames, after a `0xC00`-byte header.
  - We write the PCM and then `wpos` (+0x10). The hook advances `rpos` (+0x14) by 256 frames per tick, and only when at least 256 frames are queued.
  - We keep at most 0.3 s queued, as vi-radio does.
  - Gain is a float at +0x20: `vol/100/32768`.
  - Flush works by incrementing `flushreq` at +0x40. It's triggered by Spotify skip/seek events.
  - If the ring pointer changes, the game has restarted: we resume from the new `rpos`.
- **Wheel label:** UTF-8 text of at most 80 bytes at RVA `0xE7C6CC0`, shaped `Spotify~n~<title>~n~<artist>`. `~` is stripped from song names because it starts game text tokens. We rewrite it every 5 s because the game can clear it.
- **Ports** (`src/sink/vipatch_control.cpp`):
  - VI-Patch decides whether a player is running by checking whether **UDP 127.0.0.1:9118** is bound. We hold that port, so VI-Patch never starts its own player.
  - On game start VI-Patch sends `stop` and tries to restart its player. We ignore `stop`, so the port stays bound and VI-Patch leaves us alone.
  - If vi-radio.elf is already running, we send it `stop` (it exits) and take over both ports.
  - **UDP 9112** commands: `next`/`prev` (R2/L2 on the wheel) → Spotify next/previous. `pause`/`resume` (Radio On/Off, game closed) → gate plus Spotify pause. `vol N` → gain. `status` → a reply line in vi-radio's format.
- **Station not tuned vs pause menu:** the game clock (RVA `0xAD9857C`) stops in the pause menu. We use the same rule as vi-radio's "live broadcast":
  - Not tuned (`rpos` frozen, game clock running for more than 1.5 s): we keep consuming Spotify audio at game-time speed. Tuning back in lands wherever the station is "now".
  - Pause menu (clock stopped): we hold the song.

### Caveats
- **Everything is pinned to VI-Patch v1.9.5 and the current GTA VI build.** When either updates, re-diff `ri.c`, `vi_radio.c` and the RVAs. VI-Patch has shipped 17 releases in 10 days.
- **VI-Patch only starts the hook and the station when it thinks a player is present.** Check on the console whether `music_present()` (music files in `/data/vi-patch/radio`) gates anything besides launching vi-radio. A dummy file there may be needed.
- **Memory writes** use the SDK's `mdbg_copyin/out` (`src/game/ps5_game_memory.cpp`). VI-Patch uses OnionHEN's equivalents. Check the SDK signatures on your setup.
- **Album art on the wheel icon (`VipatchSink::iconTick`):**
  - VI-Patch makes its own pinned 128×128 RGBA UI texture for Custom's icon and hands it to the wheel through a hook (iconpick v2).
  - To change the picture, it overwrites that texture's pixel memory (`grc+0x18`, pitch 512). The change shows immediately, even with the wheel open.
  - We do the same with the current track's cover, after VI-Patch's own checks: the published entry, the image→UI-texture link, the UI-texture vtable, a 128×128 size, refcount ≥ 1 (still pinned), and aligned pixel memory. If any check fails, we leave it alone.
  - We re-assert the cover if something else overwrites it, and we follow VI-Patch if it rebuilds its texture.
  - The icon only exists after VI-Patch has built it, which happens after the wheel has been drawn once. That's why the first cover can appear a moment late.
  - Cover source:
    - Spotify: cspot's `TrackInfo.imageUrl` (`https://i.scdn.co/image/<id>`), fetched with bell's `HTTPClient` and decoded by stb_image v2.30 on a worker thread (`CoverWorker`, latest request wins). The image is centre-cropped and area-averaged to 128×128.
    - Test sources: `cover=` in `config.txt`.
  - TODO: cspot uses `cover_group.image[0]`, which may be the 64 px size. Picking the largest image would need a small cspot patch.
  - **Restriction:** with VI-Patch folders (more than one), a folder switch writes the folder picture back. We then re-assert the cover within 0.5 s. Spotify-as-folders would replace this anyway.
- **Licensing:** VI-Patch has no license file. We implement the same interface independently and copy none of its code. Credit it, and ask the author before redistributing anything derived from it.

### Next feature: folders as playlists
vi-radio publishes `folders.txt` (`k|songs|cover|name`), and VI-Patch then puts up to 16 stations on the wheel and sends `folder k` when one is tuned. Writing your Spotify playlists there, with their cover art converted to 128×128 RGBA, would give each playlist its own wheel slot.

## 4. Roadmap

| Phase | Goal | Exit criteria |
|---|---|---|
| **0 — host** | Build on Linux with `SR_WITH_CSPOT=ON` and run `TcpDebugSink` piped to `ffplay` | Phone sees "PS5 Radio"; skip/seek/pause are clean; credentials reused on restart |
| **1 — console, no game** | Cross-compile and send via elfldr (`nc <ps5> 9021 < spotify-radio.elf`). First `--tone`, then Spotify | 440 Hz then music on `nc <ps5> 9203 \| ffplay -f s16le -ar 48000 -ch_layout stereo -nodisp -`; mDNS works or the fallback is used |
| **2 — VI-Patch on console** | `--tone --sink vipatch` with vi-patch.elf loaded, then Spotify. `VipatchSink`/`VipatchControl` are written and pass host tests against a simulated hook | 440 Hz, then music, on "Custom" in a car. Pause menu holds it. R2/L2 skips. Title shows in the wheel |
| **3 — playlists as stations** | `folders.txt` + covers from Spotify playlists, `folder k` → load playlist | Each playlist is its own wheel slot |
| **4 — hardening** | AP reconnect (backoff is in `main.cpp`), watchdog, memory caps, autoplay on `DEPLETED`, speexdsp | 3-hour session with no dropouts or leaks |
| **5 — web UI** | Status/logout/queue on :9202, optional Web API PKCE | — |

### Layout
```
CMakeLists.txt                 host + PS5 (SR_PS5) + optional cspot (SR_WITH_CSPOT)
src/main.cpp                   arg parsing, sink selection, tone source, off-air drain, reconnect loop
src/audio/spsc_ring.hpp        lock-free SPSC frame ring
src/audio/resampler.hpp        stateful linear 44.1k→48k (placeholder for speexdsp)
src/audio/pcm_pipeline.*       push/pull glue: resample, backpressure, flush gate, stats
src/spotify/spotify_session.*  cspot: stored creds → Zeroconf → Spirc events → pipeline
src/spotify/now_playing.hpp    metadata DTO
src/sink/sinks.*               PcmSink/MetadataSink + TcpDebugSink, toast sink
src/sink/vipatch_sink.*        game-memory ring writer + wheel label + off-air/pause logic
src/sink/vipatch_control.*     takes over vi-radio.elf's UDP 9118 lock + 9112 commands
src/game/vipatch_layout.hpp    VI-Patch RVAs/struct layout (pinned to v1.9.5)
src/game/game_memory.hpp       process-memory interface; ps5_game_memory.cpp = mdbg impl
src/platform/platform.*        logging, PS5 notifications, private file writes
tests/pipeline_test.cpp        ring/resampler/backpressure/flush/threaded tests
tests/vipatch_sink_test.cpp    sink + control + wheel icon vs a simulated game (fake memory, ri.c hook, icon texture)
tests/cover_test.cpp           cover decode/resample, CoverWorker latest-wins
src/art/cover_art.*            JPEG/PNG -> 128x128 RGBA (stb_image, src/third_party/PROVENANCE.md)
src/art/cover_worker.*         fetch + decode album art off the audio/cspot threads
```

### Build
```sh
# host tests + tone build (no deps)
cmake -B build-host && cmake --build build-host && ./build-host/pipeline_test

# with cspot
git submodule add https://github.com/feelfreelinux/cspot third_party/cspot
git -C third_party/cspot submodule update --init --recursive
cmake -B build-host -DSR_WITH_CSPOT=ON && cmake --build build-host
```
Expect porting work in **bell** for the PS5 build (sockets, mDNS, civetweb, pthread naming). That's where most Phase 1 time will go.
