#!/usr/bin/env bash
# Installs the repository's pre-commit hook: a commit whose staged files hold anything game-derived or sensitive fails
# (tools/pkgbuilder/check-clean.sh staged; docs/CLEAN_REPO.md). Run once per clone:  tools/install-hooks.sh
# An existing pre-commit hook that is not ours is kept as pre-commit.local and run after the check.
set -euo pipefail
root=$(git -C "$(dirname "$0")/.." rev-parse --show-toplevel)
hooks=$(git -C "$root" rev-parse --git-path hooks)
case "$hooks" in /*) ;; *) hooks="$root/$hooks" ;; esac
mkdir -p "$hooks"
hook="$hooks/pre-commit"
marker="# mkw-clean-repo hook"
if [ -f "$hook" ] && ! grep -qF "$marker" "$hook"; then
    mv "$hook" "$hook.local"
    echo "install-hooks: kept the existing hook as $hook.local (run after the check)"
fi
cat > "$hook" <<EOF
#!/usr/bin/env bash
$marker (tools/install-hooks.sh): refuse game-derived or sensitive files
set -euo pipefail
root=\$(git rev-parse --show-toplevel)
"\$root/tools/pkgbuilder/check-clean.sh" staged || {
    echo "pre-commit: refused (docs/CLEAN_REPO.md). Unstage the file, or add our own art or fixtures to" >&2
    echo "tools/pkgbuilder/clean-allow.txt with the reason (hard findings cannot be allowed)." >&2
    exit 1
}
[ -x "\$(dirname "\$0")/pre-commit.local" ] && exec "\$(dirname "\$0")/pre-commit.local" "\$@"
exit 0
EOF
chmod +x "$hook"
echo "install-hooks: $hook installed"
