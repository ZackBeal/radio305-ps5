# Documentation

| Document | For |
|---|---|
| [../README.md](../README.md) | What the project is, install, controls, troubleshooting |
| [CONFIGURATION.md](CONFIGURATION.md) | Every `config.txt` key and `slx.conf` entry, optional files, network access |
| [BUILDING.md](BUILDING.md) | Host build, tests, PS5 build, mbedTLS, game signatures, reproducible builds |
| [ARCHITECTURE.md](ARCHITECTURE.md) | How the payloads, the audio path and the game-side code fit together |
| [RELEASING.md](RELEASING.md) | CI, publishing a release, what is left before going public |
| [gta6-radio-re.md](gta6-radio-re.md) | Reverse-engineering notes: every game-side finding with the evidence |
| [../CONTRIBUTING.md](../CONTRIBUTING.md) | How to contribute |
| [../CHANGELOG.md](../CHANGELOG.md) | What changed |
| [../THIRD_PARTY.md](../THIRD_PARTY.md) | Licenses of bundled and fetched components |

## Designs

- [design/song-line.md](design/song-line.md): experimental song-line design and its live-test results. The feature is off by default.

## History

Design records kept for their reasoning; they do **not** describe the current code.

- [history/original-plan.md](history/original-plan.md): the first design (an approach that was abandoned).
- [history/native-radio-plan.md](history/native-radio-plan.md): the plan for removing the VI-Patch dependency (done).
- [history/radio-host-design.md](history/radio-host-design.md): a standalone radio-host design that was not built as written.
