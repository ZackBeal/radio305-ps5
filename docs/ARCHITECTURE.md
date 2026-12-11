# Architecture

How the pieces fit. For the evidence behind every game-side fact (addresses, structures, the instructions that prove them) see [gta6-radio-re.md](gta6-radio-re.md); for configuration see [CONFIGURATION.md](CONFIGURATION.md).

![Audio flow](audio-flow.svg)

## Processes on the console

| Process (payload) | Source | Job |
|---|---|---|
| `radio305.elf` | `tools/sr-launch/` | The single payload users send: it embeds the other two (a file in `/data/radio305/launcher/payloads/` overrides the embedded copy) and sends them to elfldr (port 9021) in order. One watchdog records its PID in `/data/radio305/launcher/pid`. A resend can start missing components without creating another watchdog. The watchdog restarts crashed components with backoff; a component that removes its PID file on clean stop is left alone. |
| `slx.elf` | `port/slx/` ([slx-ps5](https://github.com/ZackBeal/slx-ps5) submodule) | Loads the unmodified x86-64 Linux **Soloist** binary into a PS5 process: maps and relocates it, gives each thread a glibc-layout TCB, and runs its libc imports through shims that translate the Linux ABI to the PS5's FreeBSD-based one. `dlopen("libpulse.so.0")` returns the built-in fake libpulse. Soloist's code is never modified. |
| `radio305-core.elf` | `src/` | Everything else: audio pipeline, inputs, and the game side. |

All of them take their settings from files, because elfldr passes no arguments.

## Audio path

1. **Soloist** (Spotify's client) decodes the stream and plays into what it believes is PulseAudio.
2. **Fake libpulse** (`port/slx/fakepulse/`, linked into `slx.elf`) accepts that, converts to 48 kHz signed 16-bit stereo, paces it in real time like a sound card, and sends it as framed PCM over TCP to `127.0.0.1:9204` (protocol: header comment of `src/source/net_source.hpp`). `pa_stream_flush` is forwarded as a FLUSH frame, so a skip drops the old song's queued audio.
3. **`NetSource`** (`src/source/net_source.cpp`) receives those frames into the **`PcmPipeline`** (`src/audio/`): a single-producer/single-consumer ring with a flush gate. Producers are serialised; the consumer stays lock-free.
4. **`NativeSink`** (`src/sink/native_sink.cpp`) keeps a ring *inside the game* fed from the pipeline (never more than about 0.3 s ahead) on its own thread, applying the make-up gain with a peak limiter (`src/audio/leveler.hpp`) on the way. Nothing on that thread may stall, or the ring underruns.
5. The game's radio **wave player** calls our **mixer** (`src/game/mixer/mixer.c`, about 1.5 KB of freestanding code). For players of the target station it writes each 256-frame mixer tick from the ring into the player's channel buffers; the game's own mixer then does 3D placement, ducking and pause. The mixer fades out and in at every gap to avoid clicks.

Music folders take the same route: a `FilePlayer` decodes local files (MP3, FLAC, Ogg Vorbis, WAV; `src/source/audio_decoder.*`, using the public-domain decoders in `src/third_party/`) into the same pipeline. The **`StationSwitch`** (`src/source/station_switch.cpp`) decides which input is active (Spotify is input 0, then your folders), pauses Spotify while another input plays, and composes what the station shows, including the status lines when Spotify has nothing to play.

## Control and metadata path

**`SoloistLink`** (`src/source/soloist_link.cpp`) is a WebSocket client of Soloist's local API (`127.0.0.1:9090`). It reports track, artist, album, cover and play state to the `MetadataSink`s, reports link state (connecting / offline / signed out / ready), and sends skip, previous, pause and resume. Covers are fetched over HTTPS with mbedTLS (`src/net/`) or plain HTTP when no CA bundle is available.

## Game side (`src/game/`)

Constraints that shape everything here:

- The game's **code is execute-only** on the console, so a payload cannot scan it. Addresses are resolved on a PC from the decrypted eboot (`tools/sigscan`, `src/game/gta6_signatures.hpp`, `src/game/sig_scan.*`). The table for 01.002.001 is compiled in (`src/game/sigs/`); a `sigscan export` to `gta6-sigs.txt` on the console is tried first, for another game version. Each signature must match exactly once. The payload checks tables against readable game data (vtables and pointers). A table that fails those checks is rejected. An older export without checks requires `sigs_unchecked=1` and is used only if no checked table matches.
- The game is **never stopped** (a ptrace stop breaks it). `GameKernel` only does kernel-side work such as protection changes and symbol lookup; game memory is read and written with `mdbg` copies.
- The SDK's kernel read/write is **not thread-safe**. Every `kernel_*` call takes one process-wide lock (`src/game/kernel_lock.hpp`).

What the payload does in the game:

| Piece | Files | What it does |
|---|---|---|
| Block | `block_mapper.*`, `boot/` | Gets a small RWX block inside the game without stopping it: a one-shot bootstrap makes the game's own audio thread call its `mmap`. The block carries a tag so a later run recognises it and skips foreign mappings. Several fallback addresses exist. |
| Mixer hook | `sink/native_sink.*`, `mixer/` | Swaps slot 0 of the radio wave player's vtable (one 8-byte write) to point at our mixer, which calls what was there before. On exit the old pointer is put back and the mixer disabled. |
| Station takeover | `station_takeover.*`, `text_store.*` | Unlocks a hidden station onto the wheel, renames it and shows the song, by writing the station's text objects. Everything is restored on exit; if another mod hooks the same place, the payload stands aside. |
| "No track" hook | `no_track.*`, `notrack/` | Empties the game's own song line for our station. |
| Wheel input | `trigger_gesture.hpp`, `sink/native_sink.*` | Reads pad state and the "radio wheel is open on our station" state from game memory. L2 / R2 tap = previous / next; both = next input. |
| Live label | `wheel_refresh.*` | The open wheel only rebuilds a label on a selection change, so one "select our station" event is queued per text change. |
| Album art | `station_icon.*`, `src/art/bc7.*` | Encodes the cover to the BC7 256×256 tiled layout of the game's streamed icons; our mixer copies it into the game. |

The takeover **replaces** the hidden station everywhere in the game, including its in-world speakers; that is why the station is renamed after the input that is playing.

## Other components

- `src/art/`: cover decoding and scaling, BC7 encoding, the "no artwork" and idle pictures, online cover lookup (Deezer / MusicBrainz) with a cache.
- `src/config.*`: configuration (see [CONFIGURATION.md](CONFIGURATION.md)).
- `src/platform/`: logging (capped log files), notifications and file helpers; the data directory is `/data/radio305` on the console and `./.radio305` on the host.
- `tools/radio-probe/`: a developer probe with both inspection and game-memory write test modes.
- `scripts/`: besides the build scripts, `soloist-bridge.py` (a PC-side stand-in for the fake libpulse, for testing the payload with Soloist on a PC), `mdns-advertise.py` and `vm.sh` (a FreeBSD test VM used while porting Soloist).

## Design history

[history/](history/): the original plan (an abandoned approach), the plan for removing the VI-Patch dependency (done), and a radio-host design that was not built as written.
