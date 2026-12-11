# Contributing

Thanks for looking. This is a small personal project, so keep changes focused.

## Build and test

```sh
scripts/fetch-mbedtls.sh
cmake -S . -B build-host && cmake --build build-host -j && (cd build-host && ctest --output-on-failure)
```

All 17 suites must pass. The Soloist loader and its fake libpulse live in the [slx-ps5](https://github.com/ZackBeal/slx-ps5) submodule (`port/slx`, `make test` there). The PS5 build and the setup are in [docs/BUILDING.md](docs/BUILDING.md). CI runs the host build and tests on every pull request.

## Style

- C++17, plus a little C for the parts that run inside the game and for the loader. Match the surrounding code; [`.editorconfig`](.editorconfig) has the basics (2-space indent, 4 for Python, LF).
- Our own code builds with `-Wall -Wextra` and **no warnings**; keep it that way.
- Don't reformat code you aren't changing, and don't move or rename files without a reason.
- Comments explain *why* and what was proven live, not what the next line does.
- Tests live in `tests/` and are registered in `CMakeLists.txt`. New behaviour that can be tested on a host should be.

## Game-side changes

- Game addresses come from **signatures** (`src/game/gta6_signatures.hpp`), never hard-coded. A signature must match **exactly once** in the eboot; check with `sigscan <eboot> resolve`.
- Record what you found, with the instruction or data that proves it, in [docs/gta6-radio-re.md](docs/gta6-radio-re.md).
- Never stop the game with ptrace, and take `sr::kernelLock()` around every kernel call (see [ARCHITECTURE](docs/ARCHITECTURE.md#game-side-srcgame)).
- If you change `mixer.c`, `boot.s` or `notrack.s`, run the `build.sh` next to it and commit the regenerated header.
- Changes that touch the game can crash it or hang the console. Say how you tested them and on what game version.

## No personal data, no secrets

Do not commit, or paste into issues and pull requests: Spotify usernames or API keys, Soloist data, account, console or PSN IDs, IP addresses, host names, MAC addresses, kernel logs (they contain account IDs), or local paths such as `/home/<name>/...`. Use placeholders like `<console-ip>`. `.gitignore` already covers the usual places.

## What can't be contributed

- Spotify's Soloist binaries or any key or credential.
- Game files, or anything extracted from the game beyond the facts needed to find an address.
- Code copied from projects without a license that allows it. In particular, [VI-Patch](https://github.com/ZiZc3/VI-Patch) has no license: it may be read for facts and leads, but none of its code may be used. Every game-side fact here is checked in the game itself.
- Any change that patches Soloist or spoofs another machine's identity to Spotify.
- Downloads without a pinned version and SHA-256.

## Pull requests

Describe what changed and why, tick the checklist in the template, and update [CHANGELOG.md](CHANGELOG.md) under "Unreleased" when behaviour or configuration changes. By contributing you agree your work is licensed under GPL-3.0-or-later, like the rest of the project.
