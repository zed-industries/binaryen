# Zed Binaryen distribution

This fork follows upstream Binaryen, currently 134 and the changes on upstream
`main` up to `a416df179`, plus the DWARF discriminator and source-location
repairs used by Zed. Full DWARF support is enabled in production builds.

Upstream is merged in, not rebased onto, so `main` only moves forward. The
fork's own changes are the difference from the merged upstream commit. Its
DWARF updater in `src/wasm/wasm-debug.cpp` replaces upstream's, including
upstream's repair of scope ranges: take the fork's side of that file when
merging, then run upstream's DWARF tests to see what its changes ask for.

Every push to `main` runs `.github/workflows/production.yml`. Both platform jobs
must pass the focused DWARF regressions against the packaged tools before a
release is published. The workflow can also be dispatched on `main`; published
assets are never overwritten by the workflow.

Upstream's `create_release.yml` is not kept. It runs on any pushed tag and
uploads differently built archives under the same names, replacing these.

For source commit `<sha>` (the full 40-character Git SHA):

- `wasm-opt --version` reports `wasm-opt version 134-zed-<sha>`.
- The release tag is `version_134-zed-<sha>`.
- Archives are `binaryen-version_134-zed-<sha>-x86_64-linux.tar.gz` and
  `binaryen-version_134-zed-<sha>-arm64-macos.tar.gz`.
- Each archive has one root directory, `binaryen-version_134-zed-<sha>`, containing
  `bin/wasm-opt`, `bin/wasm-as`, `bin/wasm-dis`, `LICENSE`, and `SOURCE_COMMIT`.
- Downloads use
  `https://github.com/zed-industries/binaryen/releases/download/<tag>/<archive>`.
- Releases contain `SHA256SUMS` and per-archive `.sha256` files.

Trunk 0.21.14 extracts the third whitespace-separated token of `--version` and
prepends `version_`. Keep the distinct fork identifier in that token, not in a
parenthesized suffix. Configure the corresponding full `version_134-zed-<sha>`
identifier in Trunk and install this distribution's `wasm-opt` on `PATH`.

Linux binaries target x86_64 and glibc 2.35 or newer. Binaryen, libstdc++, and
libgcc are statically linked; the system glibc and dynamic loader are required.
macOS binaries target ARM64 and macOS 14 or newer, with only system dylibs.
The workflow checks runtime dependencies before publication.

Verify downloads before extracting:

```sh
sha256sum --check SHA256SUMS # use shasum -a 256 --check on macOS
gh attestation verify --repo zed-industries/binaryen <archive>
```

GitHub build-provenance attestations bind each archive's digest to its source
commit and workflow run. Use commit-pinned URLs and a checked-in checksum in
consumers; never discover production versions through the latest release.
