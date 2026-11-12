# MKW native

A personal-use, native PS5 homebrew port of Mario Kart World built by static recompilation of
a legally dumped copy: the game's ARM64 code is translated ahead of time to C and compiled for the
PS5's Zen 2 CPU; Horizon services are reimplemented natively; NVN2 maps to Vulkan on the PS5's
RADV driver.

**This repository contains tooling and runtime only.** No game files, keys, decrypted data,
recompiled output, translated shaders or caches are ever committed; anyone using it needs their
own dump.

Status: Phase 0 done. See [docs/STATE.md](docs/STATE.md).

## Building the PS5 package

From your own decrypted Mario Kart World 1.0.0 dump (an `exefs/` + `romfs/` folder, a RomFS image, an archive of
them; the builder does not decrypt and reads no keys), on a Mac with the prerequisites of [docs/BUILD.md](docs/BUILD.md):

```bash
./build-ps5-pkg.sh --doctor                 # what is installed, what is missing
./build-ps5-pkg.sh /path/to/dump --dry-run  # the plan
./build-ps5-pkg.sh /path/to/dump            # -> <MKW_WORK_DIR>/pkgbuilder/out/UP9000-PPSA99203_00-MKWPORT000000001.pkg
tools/install-hooks.sh                      # once: the pre-commit check (docs/CLEAN_REPO.md)
tools/ci-clean.sh                           # before every push: tree, history, builder tests
```

A first build takes ~3.5-4 h; re-runs skip what is up to date. Installing on the console, where saves live, the dump
forms and the stages: [docs/BUILD.md](docs/BUILD.md).

## Layout

```
recomp/    ARM64 -> C lifter (recomp/src) and the header lifted code includes (recomp/rt/cpu.h)
runtime/   native Horizon service replacements (Phase 2)
gfx/       NVN2 -> Vulkan (Phase 3)
shaders/   offline shader translator (Phase 3)
audio/ input/ platform/   host implementations; platform/ps5/docker is the title build image
payloads/  PS5 payloads: hello (probe), liftcheck (lifter tests on the console)
titles/    PS5 titles: capdump (Vulkan capability dump)
tools/     ps5/ (console loop), dump/ (dump checks)
tests/     lifter/ (differential tests)
docs/      STATE, DECISIONS, EMULATION_LEDGER, REFERENCES, DEPENDENCIES, HARDWARE
```

## Common commands

```bash
cmake -S . -B build -G Ninja && ninja -C build && ctest --test-dir build --output-on-failure
make -C payloads && make -C payloads liftcheck
tools/ps5/up.sh                                   # console services (docs/HARDWARE.md)
tools/ps5/run-payload.sh build/ps5/hello.elf
tools/ps5/run-payload.sh build/ps5/liftcheck.elf
tools/ps5/container-setup.sh                      # once: Linux image + RADV build
tools/ps5/build-title.sh capdump
python3 tools/ps5/run-title.py build/ps5/titles/PPSA99201 --tag capdump --pull capdump.json
```

Local settings (console IP, SDK and driver paths, dump location) go in `config/local.env`,
copied from `config/local.env.example`; it is gitignored.
