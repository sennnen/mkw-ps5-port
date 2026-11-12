#!/usr/bin/env bash
# Mario Kart World 1.0.0 dump in, PS5 package out: see docs/BUILD.md. The logic is in tools/pkgbuilder/build.sh.
exec "$(cd -- "$(dirname -- "$0")" && pwd)/tools/pkgbuilder/build.sh" "$@"
