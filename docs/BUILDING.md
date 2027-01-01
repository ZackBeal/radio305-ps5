# Building and testing

Two kinds of build: **host** (tests and the `sigscan` tool, on your PC) and **PS5** (the payloads, cross-compiled with the PS5 payload SDK).

## Host build and tests

Needs: CMake 3.20+, a C++17 compiler (GCC or Clang), `curl`, `tar` with bzip2 support, and git submodules (`git clone --recursive`, or `git submodule update --init` in an existing clone).

```sh
scripts/fetch-mbedtls.sh                       # once: pinned mbedTLS into third_party/mbedtls
cmake -S . -B build-host
cmake --build build-host -j
(cd build-host && ctest --output-on-failure)
```

- **17 test suites.** The Soloist loader's own tests (fake libpulse) run in its repository, [slx-ps5](https://github.com/ZackBeal/slx-ps5) (`port/slx`, `make test`).
- `-DSR_WITH_TLS=OFF` builds without mbedTLS and skips the fetch step. HTTPS artwork downloads require a TLS-enabled build.
- The host build also produces the `sigscan` tool (`build-host/sigscan`).
- `build*/` and `dist/` are git-ignored. Keep build trees out of `/tmp` if it is small on your machine; `-B` can point anywhere.

### mbedTLS

HTTPS for album art uses mbedTLS **3.6.8** (LTS), built from source as a static library with programs and tests off. `scripts/fetch-mbedtls.sh` downloads the release tarball from the Mbed-TLS GitHub releases and checks its SHA-256 (`bc54b818e87f49c0b3281dd85d24adaede0e63b4e822e3fbd49c005a38b9595b`) **before** unpacking it into `third_party/mbedtls`. If that directory already exists (a checkout or a symlink to one) the script does nothing. `third_party/` is git-ignored. To change the version, change the version and hash in the script together, and note it in [THIRD_PARTY.md](../THIRD_PARTY.md).

## PS5 build

Needs the [PS5 payload SDK](https://github.com/ps5-payload-dev/sdk) **v0.50** and a complete system LLVM (including `ld.lld`). The CI downloads the SDK release zip and checks it against `2993a69e52fea04a32bf1753318fc60b3f918ab635bdf946870e7d1849557bb2` (SHA-256); do the same if you fetch it yourself.

v0.50 has no kernel offsets for firmware 14.23, 14.40 or 14.42, and payloads built with it do nothing there. The CI therefore rebuilds the SDK's C runtime from a pinned later commit with `scripts/patch-sdk-crt.sh` (the source tarball is checked against its SHA-256). Run it once on your own copy of the SDK if you need those firmwares; it overwrites the files in `$PS5_PAYLOAD_SDK/target/lib` that come from `crt/`.

Export the SDK path so all three build scripts can see it:

```sh
export PS5_PAYLOAD_SDK=/path/to/ps5-payload-sdk
```

(`LLVM_CONFIG` defaults to `/usr/bin/llvm-config`; set it if your LLVM lives elsewhere.) Then:

```sh
scripts/fetch-mbedtls.sh
scripts/fetch-ca-bundle.sh  # pinned Mozilla CA bundle -> third_party/ca-bundle/cacert.pem (optional, see below)
scripts/build-ps5.sh        # -> dist/radio305-core.elf (+ .sha256)
OUT=dist/soloist-ps5 port/slx/build-ps5.sh   # -> dist/soloist-ps5/slx.elf (the slx-ps5 submodule)
tools/sr-launch/build-ps5.sh  # -> dist/radio305.elf (+ .sha256), the single payload users send
```

### The single-payload launcher (`radio305.elf`)

`tools/sr-launch/build-ps5.sh` builds the launcher from `tools/sr-launch/launch.c` plus `tools/sr-launch/blobs.S`, which embeds (`incbin`) `dist/radio305-core.elf`, `dist/soloist-ps5/slx.elf`, `examples/radio305.config.txt` and `examples/slx.conf` — so build those two payloads first; the script stops with a clear error if either is missing. The version logged at start (`sr-launch <version>`) comes from `git describe --tags --always --dirty`, passed as `-DSR_VERSION` (fallback `"unknown"`). Set `PS5_PAYLOAD_SDK` in the environment first, as for the other PS5 builds.

If `third_party/ca-bundle/cacert.pem` exists it is embedded too and written to `/data/soloist/ca-bundle.pem` on first run; without it the launcher builds with an empty CA blob and writes no bundle (`scripts/fetch-ca-bundle.sh` fetches the pinned bundle).

At start the launcher creates `/data/radio305/launcher`, `/data/radio305(/music)` and `/data/soloist(/data,/cache)`, writes the example `config.txt`/`slx.conf` (and the CA bundle) only if missing — never overwriting user files — and sends the embedded payloads to elfldr, unless `/data/radio305/launcher/payloads/<name>.elf` exists, which then overrides the embedded copy. If `/data/soloist/soloist` is missing it logs that, shows a notification, and runs the radio without slx.

`port/slx/build-ps5.sh` (from the [slx-ps5](https://github.com/ZackBeal/slx-ps5) submodule) copies the PulseAudio headers from `/usr/include/pulse`, so it needs them installed. `radio-probe.elf` (the reverse-engineering probe, which includes write tests) is another target of the PS5 CMake build: `cmake --build build-ps5 --target radio-probe`. The probe reads and writes its files under `/data/radio305/probe/`; the parent `/data/radio305` must already exist.

### The in-game pieces are prebuilt

The few bytes that run *inside the game* (`src/game/mixer/mixer.c`, `src/game/boot/boot.s`, `src/game/notrack/notrack.s`) are checked in as generated headers (`*_bin.h`). If you change one of those sources, run the `build.sh` next to it (needs `clang`, `ld.lld`, `llvm-objcopy`, `llvm-mc` and `python3`) and commit the regenerated header with it.

### Reproducible builds

The build is set up so the binaries contain no absolute source paths (`-ffile-prefix-map` in `CMakeLists.txt`, which also covers mbedTLS) and a build ID that is a hash of the output rather than a random UUID (`--build-id=md5` for PS5 targets). Our own code builds with `-Wall -Wextra` and no warnings. Two builds of the same commit with the same toolchain should therefore produce identical files; this has not been checked across different machines.

## Game signatures

The game's code is execute-only on the console, so the payload cannot scan it. Instead the addresses are resolved on a PC against a decrypted copy of the game's eboot. The table for **01.002.001** is committed (`src/game/sigs/`, addresses and live checks only, no game code) and compiled into the payload. For another game version, export your own and put it on the console; it is preferred over the built-in one when its checks match:

```sh
build-host/sigscan /path/to/eboot.bin resolve              # checks every signature matches exactly once
build-host/sigscan /path/to/eboot.bin export > gta6-sigs.txt
```

Copy `gta6-sigs.txt` to `/data/radio305/gta6-sigs.txt` on the console (the `sigs=` setting). The export ends with `check.<address>=<value>` lines: pointers in the game's vtables, which the payload reads in the running game before using the table. At least three quarters of those checks must match. Older exports without `check.` lines are refused by default; `sigs_unchecked=1` allows one only if no checked table matches. After changing signatures, regenerate the built-in table with the same command into `src/game/sigs/PPSA38500-01.002.001.txt`. `export` fails if any signature does not resolve, which is how a game update shows up. Signatures live in `src/game/gta6_signatures.hpp`, and each must match exactly once. How they were derived: [gta6-radio-re.md](gta6-radio-re.md). `sigscan` has more modes for research (`find`, `xref`, `calls`, `q`, `rank`); the comment at the top of `tools/sigscan/sigscan.cpp` lists all modes (the usage line it prints is shorter).

## Release builds

GitHub Actions builds and publishes release artifacts: see [RELEASING.md](RELEASING.md).
