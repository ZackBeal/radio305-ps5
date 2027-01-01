# Third-party components

This project's own code is [GPL-3.0-or-later](LICENSE). The components below keep their own licenses. Per-file versions, sources and SHA-256 hashes of the vendored files are in [src/third_party/PROVENANCE.md](src/third_party/PROVENANCE.md).

## Vendored in the repository (`src/third_party/`)

| Component | Used for | License |
|---|---|---|
| [dr_mp3, dr_flac, dr_wav](https://github.com/mackron/dr_libs) (mackron) | decoding your local music | public domain or MIT-0 (dual) |
| [stb_vorbis, stb_image](https://github.com/nothings/stb) (nothings) | Ogg Vorbis decoding; reading cover images | public domain or MIT (dual) |
| [nlohmann/json](https://github.com/nlohmann/json) 3.11.2 | Soloist's WebSocket messages | MIT |
| [Apple ALAC](https://github.com/macosforge/alac) reference decoder, locally modified (`src/third_party/alac/`) | decoding AirPlay's Apple Lossless audio | Apache-2.0 (`src/third_party/alac/LICENSE`) |
| AirPort Express RSA key data from [mikebrady/shairport-sync](https://github.com/mikebrady/shairport-sync) v4.3.7 (`src/airplay/raop_key.hpp`, key data only) | AirPlay 1 challenge signing and session key unwrap | MIT |

The license text for each is in the header of its file, except ALAC, whose license is `src/third_party/alac/LICENSE`. The locally modified ALAC files carry modification notices at the top; see [PROVENANCE.md](src/third_party/PROVENANCE.md).

## Fetched at build time (not in the repository)

| Component | Used for | License | How |
|---|---|---|---|
| [Mbed TLS](https://github.com/Mbed-TLS/mbedtls) 3.6.8 | HTTPS for album art | Apache-2.0 or GPL-2.0-or-later (your choice) | `scripts/fetch-mbedtls.sh`, SHA-256 checked, statically linked into `radio305-core.elf` |
| Mozilla CA certificate data via [curl.se](https://curl.se/ca/certs.html) | TLS trust roots, embedded in `radio305.elf` and written to `/data/soloist/ca-bundle.pem` | MPL-2.0 | `scripts/fetch-ca-bundle.sh` (pinned dated bundle), SHA-256 checked |
| [PS5 payload SDK](https://github.com/ps5-payload-dev/sdk) v0.50, with its C runtime rebuilt from commit `ca939c8` (`scripts/patch-sdk-crt.sh`) | cross-compiling the payloads; its runtime libraries are linked into them | see the SDK's repository (not summarised here) | the CI downloads the release zip and checks its SHA-256; local builds use your own copy |

Release binaries therefore contain Mbed TLS, the vendored ALAC decoder and parts of the SDK; whoever distributes them must meet those licenses (notices and corresponding source). See [docs/RELEASING.md](docs/RELEASING.md).

## Not included, never redistributed

- **Spotify Soloist** is Spotify's proprietary client. It is not bundled, patched or redistributed; you obtain it from Spotify yourself ([README](README.md#add-spotify-optional)).
- **GTA VI** code and assets are not included. Only derived facts (addresses, signatures) are, in [docs/gta6-radio-re.md](docs/gta6-radio-re.md) and `src/game/gta6_signatures.hpp`.

## Credits for ideas, not code

**VI-Patch** by ZiZc3 and contributors was used for leads on where to look in the game. No VI-Patch code is used here. The one overlap is that the vendored decoder files (dr_libs, stb) were copied from VI-Patch's pinned source tree; they are the unmodified upstream public-domain files (see [PROVENANCE.md](src/third_party/PROVENANCE.md)), not VI-Patch's own code.
