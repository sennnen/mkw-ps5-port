# Working on this repository

- Start every session by reading `docs/STATE.md` and `docs/DECISIONS.md`. End every session by
  updating `docs/STATE.md` (what works, what's broken, next three steps) and appending decisions.
- Never commit game files, keys, decrypted data, lifted C, translated shaders, caches or anything
  derived from the game. The dump lives outside the repo (`MKW_DUMP_DIR` in `config/local.env`).
- Ground truth is the real Switch 2 (captures from the user), the Arm ARM and the binary, never an
  emulator. Label every unverified Switch 2 or PS5 claim as unverified.
- Code from other projects only as the user decided: mkw-recomp (MIT) is the base of the port and
  lives in `mkwr/` with its licence files (D-054); anything else taken keeps its licence file and
  is noted in `docs/REFERENCES.md`. The repository's own code is GPL-3.0-or-later (`LICENSE`,
  D-138, `docs/LICENSING.md`): code under a GPL-3.0-compatible licence (GPL-3.0, GPL-2.0-or-later,
  LGPL, MIT, BSD, zlib, Apache-2.0) may be taken with its copyright notice and licence kept;
  GPL-2.0-only code, code without a licence or "all rights reserved", and anything from Nintendo,
  Sony or NVIDIA never. New dependencies and their licences go in `docs/DEPENDENCIES.md`.
- Lifter changes: `ninja -C build && ctest --test-dir build --output-on-failure`, then
  `make -C payloads liftcheck && tools/ps5/run-payload.sh build/ps5/liftcheck.elf` on the console.
- Console loop: the user runs the jailbreak (elfldr on 9021); everything after that is
  `tools/ps5/up.sh`, which also starts etaHEN/kstuff and ShadowMountPlus when missing. Rules
  learnt in the framegen project (`~/Developer/ps5-framegen/README.md`, "Rules learnt the hard
  way") still apply. Ask before anything that could brick, wipe or update firmware.
- Network traffic to the console goes through `nc` and `curl`: Python sockets are blocked by
  macOS Local Network privacy on this machine.
