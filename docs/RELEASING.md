# CI and releases

## Workflows

| Workflow | When | What |
|---|---|---|
| [`ci.yml`](../.github/workflows/ci.yml) | pull requests, pushes to branches other than `main`, manual | host build and all 17 test suites on Ubuntu (PulseAudio headers from apt; mbedTLS through `scripts/fetch-mbedtls.sh`, SHA-256 checked) |
| [`build-release.yml`](../.github/workflows/build-release.yml) | pushes to `main`, `v*` tags, manual | the same host tests, then the PS5 payloads built with the PS5 payload SDK v0.50 (the zip's SHA-256 is checked), `SHA256SUMS`, uploaded as the `ps5-payloads` artifact; on a `v*` tag, also published as a GitHub Release |

Actions are pinned by commit SHA. Both workflows only read the repository, except the release job, which needs `contents: write` to create the release.

## Publishing a release

Tag the commit you want to ship and push the tag:

```sh
git tag v0.1.0
git push origin v0.1.0
```

After the tests and builds pass, the release gets `radio305.elf` (the one payload users send), the separate `radio305-core.elf` and `slx.elf`, and `SHA256SUMS`. Users verify downloads with `sha256sum -c SHA256SUMS`. Soloist is supplied separately and is never part of a release.

`radio305.elf` is the one payload most users send: it embeds `radio305-core.elf`, `slx.elf`, the example configs and (when fetched) the CA bundle, creates the folders and default configs on first run, and falls back to a developer override under `/data/radio305/launcher/payloads/` when those files are present. The workflow builds it with `tools/sr-launch/build-ps5.sh` after the other two payloads.

Before tagging, move the "Unreleased" entries in [CHANGELOG.md](../CHANGELOG.md) under the new version.

## Before the repository goes public

- [ ] Include license notices and make the corresponding source for the PS5 release binaries available, including the pinned SDK source and build scripts (see [THIRD_PARTY.md](../THIRD_PARTY.md)).
- [x] Credit VI-Patch's author for the leads this builds on (its code is not used): done in the README.
- [x] `port/slx` became its own repository, [slx-ps5](https://github.com/ZackBeal/slx-ps5) (public), used here as a submodule pinned to a tag.
- [x] Review Spotify's Soloist documentation and terms, and document what users must supply.
- [x] Re-scan tracked files and Git history for personal information and credentials (repeat before publishing).
- [ ] Resolve Spotify's platform and in-game audio restrictions before public distribution.
- [ ] Review commit author names and e-mail addresses in the history before making it public (older commits may carry a work address).
