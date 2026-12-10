# Changelog

All notable changes to this project. The format follows [Keep a Changelog](https://keepachangelog.com/en/1.1.0/). There are no tagged releases yet, so everything is under "Unreleased", grouped by development stage (dates are the commit dates).

## [Unreleased]

### Added
- **Spotify on GTA VI's Custom radio, fully on the PS5** (2026-12-08): Soloist, Spotify's unmodified Linux client, runs through `slx` (a Linux-ELF loader with a built-in fake libpulse); `spotify-radio.elf` feeds its audio into the game; `sr-launch.elf` starts and watches both.
- GitHub Actions workflow that runs the host tests and builds the PS5 payloads, publishing a release with `SHA256SUMS` on `v*` tags (2026-12-08).
- **Native audio path** (2026-12-09): our own mixer in the game's radio wave player, installed without stopping the game (no ptrace), through a block the game's own audio thread maps. A signature scanner (`sigscan`) resolves game addresses from the eboot on a PC.
- **Station takeover** without VI-Patch (2026-12-09): the hidden Thrillbilly Mud Club Radio is unlocked onto the wheel, renamed and shows the song; the game's own song line is emptied.
- **Wheel input** (2026-12-09): L2 previous, R2 next, L2+R2 next input, with a button hint line under the song.
- **Inputs without VI-Patch** (2026-12-10): your music folders (console and USB) as extra inputs after Spotify, with folder names, pictures and a remembered last input.
- **Live label** (2026-12-10): the open wheel shows a new song at once.
- **Album art on the wheel icon** (2026-12-10): Spotify covers, embedded and folder art of local songs, optional online lookup (Deezer or MusicBrainz) over HTTPS (mbedTLS 3.6.8), and a "no artwork" picture.
- **Idle states** (2026-12-10): the station shows *Starting...*, *Offline*, *Not signed in* or *Nothing playing* instead of a blank name, with a matching picture and no Skip hint.
- Documentation of Soloist requirements and the privacy review (2026-12-08); reverse-engineering notes in `docs/gta6-radio-re.md`.

### Changed
- **VI-Patch is no longer needed or supported** (2026-12-10): its sink, control protocol, layout and stage-1 path were removed; `sink=native` is the default and only game sink. `sr-launch` starts only the radio payload and `slx`.
- The mixer plays one wave player per station, so a second player of the same station can't double the level (2026-12-09).
- Quick taps on the triggers each skip (no cooldown, 35 ms release debounce, 10 ms polling with the wheel open) (2026-12-10).
- The payload steps aside cleanly when another mod hooks the same place mid-session, and uses fallback block addresses if the first is taken (2026-12-10).
- The original README text diagram was replaced with scalable artwork, `docs/audio-flow.svg` (2026-12-08).
- Original project code is licensed GPL-3.0-or-later (2026-12-08).

### Fixed
- Race and lifetime fixes from a QA pass (2026-12-10): a detached cover thread outliving its owner, two sources pushing into the audio ring at once around an input switch, and shutdown order.
- Concurrent kernel read/write from two threads could freeze the console; every kernel call now takes one lock and game memory goes through `mdbg` first (2026-12-09).
- Skips: Soloist's flush is forwarded, so the new song no longer queues behind the old one's audio; the mixer fades at every gap (2026-12-10).
- Wheel text is cleaned (valid UTF-8, no markup characters, collapsed whitespace, cut at a word) (2026-12-10).

### Removed
- The cspot (open-source Spotify client) path, which Spotify's servers no longer serve audio keys to; kept only as history in `docs/history/` (2026-12-10).
- ptrace-based probe modes and unused stage-2 code (2026-12-10).

### Documentation
- Documentation rework: README rewritten; added `docs/CONFIGURATION.md`, `docs/BUILDING.md`, `docs/ARCHITECTURE.md`, `docs/RELEASING.md`, `CONTRIBUTING.md`, `THIRD_PARTY.md`, issue and PR templates, `.editorconfig` and a CI workflow for pull requests. The historical plans moved to `docs/history/`.
