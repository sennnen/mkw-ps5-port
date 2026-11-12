#!/usr/bin/env bash
# The repository's cleanliness check, as a CI job would run it (docs/CLEAN_REPO.md): the tree, the whole history and
# the dump detection's tests (synthetic inputs only). Exit status 0 only when all pass. Needs git and python3.
#   tools/ci-clean.sh
set -uo pipefail
cd "$(dirname "$0")/.."
rc=0
echo "== check-clean tree";    tools/pkgbuilder/check-clean.sh tree    || rc=1
echo "== check-clean history"; tools/pkgbuilder/check-clean.sh history || rc=1
echo "== dump detection tests"; python3 -I tools/pkgbuilder/test_detect.py || rc=1
if [ "$rc" = 0 ]; then echo "ci-clean: all passed"; else echo "ci-clean: FAILED"; fi
exit "$rc"
