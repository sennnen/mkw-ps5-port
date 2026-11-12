#!/usr/bin/env bash
# Fails when the repository holds anything that looks game-derived or sensitive (docs/CLEAN_REPO.md).
#   tools/pkgbuilder/check-clean.sh [tree|staged|history] [--verbose]
#     tree     (default) every file git would take: tracked, and untracked not ignored
#     staged   the index's content of the files a commit adds or changes (the pre-commit hook, tools/install-hooks.sh)
#     history  every blob reachable from any ref, with the commit that added each problem (reports only: history is
#              never rewritten by this tool)
# The checks are in tools/pkgbuilder/check_clean.py: names, folders, magic bytes (NSO, NRO, PFS0, HFS0, NCA, XCI, NPDM,
# RomFS, BNTX, BFRES, SARC, Yaz0, zstd, SPIR-V, ASTC, KTX, DDS, ELF, Mach-O, PE, SELF, SQLite, packages), lifted C, key
# lines, private keys, certificates and tokens; binaries, files over 2 MiB, pictures over 32 KiB, fonts and media only
# for the paths of tools/pkgbuilder/clean-allow.txt. tools/ci-clean.sh runs tree + history + the builder's tests.
set -euo pipefail
cd "$(dirname "$0")/../.."
exec python3 -I tools/pkgbuilder/check_clean.py "$@"
