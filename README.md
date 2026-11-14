# MKW native

A personal-use native port of Mario Kart World (Switch 2) to a jailbroken PS5. It is based on mkw-recomp (`mkwr/`):
the game's ARM64 code is recompiled ahead of time to C and built for the PS5's Zen 2 CPU, Horizon services are
reimplemented natively, and NVN2 maps to Vulkan on the PS5's RADV driver, with a PS5 platform layer of ours.

**This repository contains tooling and runtime only.** No game files, keys, decrypted data, recompiled output,
translated shaders, art or caches are ever committed; everything game-derived is made on the owner's machine from
the owner's own dump (`docs/CLEAN_REPO.md`).

## Status (2026-11-14)

The game plays on the console from boot through VS, Grand Prix, Knockout Tour, Free Roam and time trial. A VS race in
60 fps mode runs at 59.2-59.9 fps, with a few late frames a minute left in the laps. Output is 4K at 119.88 Hz with
VRR, and HDR10 follows the console's output; 5.1 audio; DualSense input. Upstream mkw-recomp was merged on
2026-11-14. The package is built on the Mac but not yet installed on the console. Details, open problems and next
steps: [docs/STATE.md](docs/STATE.md); decisions: [docs/DECISIONS.md](docs/DECISIONS.md).

## Building

From your own decrypted Mario Kart World 1.0.0 dump (the builder does not decrypt and reads no keys), on a Mac with
the prerequisites of [docs/BUILD.md](docs/BUILD.md):

```bash
./build-ps5-pkg.sh --doctor                 # what is installed, what is missing
./build-ps5-pkg.sh /path/to/dump --dry-run  # the plan
./build-ps5-pkg.sh /path/to/dump            # -> <MKW_WORK_DIR>/pkgbuilder/out/*.pkg
tools/ci-clean.sh                           # before every push: tree, history, builder tests
```

Installing on the console and what is unverified there: [docs/BUILD.md](docs/BUILD.md) and
[docs/PS5_PKG.md](docs/PS5_PKG.md). The development loop (`tools/ps5/build-mkwr.sh`, `tools/ps5/up.sh`,
`tools/ps5/harness.sh`) is in docs/STATE.md. Local settings (console IP, SDK and driver paths, dump location) go in
`config/local.env`, copied from `config/local.env.example`; it is gitignored.

## Layout

```
mkwr/            mkw-recomp (MIT) with the PS5 port's changes (mkwr/UPSTREAM.md lists them)
build-ps5-pkg.sh the package builder (tools/pkgbuilder/)
tools/ps5/       console loop, test runs, packaging, pipeline and texture bakes, RADV patches
payloads/        PS5 payloads (kstuffctl, probes)
titles/          PS5 title metadata and test titles
docs/            STATE, DECISIONS, BUILD, PS5_PKG, OUTPUT_MODES, PERF_60, DEPENDENCIES, REFERENCES
recomp/ runtime/ gfx/ shaders/   our own earlier lifter and runtime, superseded by mkwr/ (D-054), kept for reference
```

## Licences

Copyright (C) 2026 the mkw-ps5-port authors. The code and documents of this repository are licensed under the GNU
General Public License, version 3 or (at your option) any later version ([LICENSE](LICENSE)). `mkwr/` contains
mkw-recomp, MIT (`mkwr/LICENSE`), with the port's changes under GPL-3.0-or-later as listed in `mkwr/UPSTREAM.md`.
Third-party files keep their own licences, next to them, in their headers or in `mkwr/THIRD_PARTY_NOTICES`.
Which files are whose, the licences linked into the console binaries (the PS5 payload SDK and PS5_Vulkan, both
GPL-3.0-or-later, not vendored here) and why this licence: [docs/LICENSING.md](docs/LICENSING.md). Dependencies are in
`docs/DEPENDENCIES.md`, sources read or taken in `docs/REFERENCES.md`.
