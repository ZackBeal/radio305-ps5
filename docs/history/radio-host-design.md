> **History: a design that was not built as written.** The standalone radio host with a local channel protocol (port 9210) was never implemented; the station takeover, mixer and wheel input it describes were built directly into `spotify-radio.elf`. For what exists, see [ARCHITECTURE](../ARCHITECTURE.md).

# Radio host: a standalone, community-extensible radio for GTA VI

Status: design (2026-12-09). Replaces VI-Patch entirely. Builds on what is proven live in
[`docs/gta6-radio-re.md`](../gta6-radio-re.md): our own block in the game without ptrace, the native mixer, and
thread-safe kernel access.

## Goals

- **One game-side core, `radio-host.elf`**, is the only thing that touches GTA VI. No code caves,
  no patched game instructions, never a ptrace stop. Data writes, plus one vtable pointer.
- **Anyone can add a radio channel** without knowing GTA's internals: a local protocol on
  127.0.0.1, so a channel can be any payload in any language.
- **Survives game updates** by signatures (`sigscan export`). On an unknown version the host
  refuses to hook and says which signature failed.
- GPL-3.0-or-later, like the rest of this repo. Soloist is never bundled.

## Pieces

| Piece | Where | Notes |
|---|---|---|
| Block + bootstrap | `src/game/block_mapper.*`, `src/game/boot/` | done, live |
| Mixer | `src/game/mixer/` | done, live; one 256-frame block per mixer tick |
| Station unlock | to do | the hidden station 0xFD094486 (index 39 in the list): flags, wheel order, wheel list/count |
| Name + song line | to do | text object for the station's hash: point its string at our text in our block |
| Stereo | to do | station effect at asset+0x2C |
| Icon | to do | UI entry icon key + BC7 cover into the streamed icon (`src/art/bc7.*`, proven) |
| Input | to do | pad 0 held/previous bits, wheel-open = radio callback at `radio_mgr+0xD78`. With the wheel open on our station: **L2 = previous, R2 = next, L2+R2 together = next channel** (the user's choice, 2026-12-09, instead of VI-Patch's L3). A skip fires on release, and only if the other trigger wasn't pressed meanwhile, so a two-trigger press never skips first |
| Channels | to do | the local protocol below; L2+R2 cycles channels |
| Kernel access | `src/game/kernel_lock.hpp` | every `kernel_*` call under one lock; memory via mdbg |

## Host station (config)

`radio_station=thrillbilly` (default) | `vault` | a station hash (`0x914C61B6`). The game has no
spare station, so the host takes over a hidden one: unlock, name, icon and the mixer target all
follow it. The takeover replaces that station everywhere, its in-world speakers included.

| Name | Hash | Sound id (01.002.001) | Notes |
|---|---|---|---|
| Thrillbilly Mud Club Radio | 0xFD094486 | 52 | hidden (byte+1 0x12); unlock proven 2026-12-09; the station VI-Patch used |
| The Vault Radio | 0x914C61B6 | 35 | hidden: right after the wheel entries, not counted; byte+1 0x06 (bit 0x04 maybe "locked") |

At startup the host checks that the chosen station is off the wheel (or already ours). Later
option: one hidden station per channel instead of L2+R2 cycling.

## Channels: the local protocol (draft)

TCP `127.0.0.1:9210`. One connection = one channel on the Custom station. Messages are
`u32 type, u32 length, payload` (little-endian).

Client → host:
- `HELLO` `{u16 version, name (UTF-8)}`: the channel's name, shown on the wheel
- `PCM` s16 stereo, 48 kHz interleaved frames; the host buffers about 0.3 s and asks for more by
  window (`WANT`) so clients never run ahead of real time
- `META` `{title, artist, album}` (UTF-8, `\0`-separated): the song line
- `COVER` JPEG or PNG bytes: the wheel icon (the host scales and BC7-encodes it)
- `FLUSH`: drop the queued audio (skip, seek)

Host → client:
- `WANT {u32 frames}`: room in the buffer
- `EVENT {u32 code}`: next, previous, pause, resume, on air, off air, wheel open, wheel closed,
  selected, deselected (L3 moved to or away from this channel)

Built-in channels: local music (one channel per folder of `/data/radio/`, same rules as today's
folders) and, as a separate client, spotify-radio (Soloist).

## Migration

1. Unlock, name, stereo, icon, input inside the current spotify-radio's native sink (fast
   iteration), each tested live.
2. Split: the game-side code becomes `radio-host.elf`; spotify-radio becomes a channel client.
3. `sr-launch` starts radio-host, then the channels, no VI-Patch. `vipatch_*` code and
   `vipatch_layout.hpp` are removed.
