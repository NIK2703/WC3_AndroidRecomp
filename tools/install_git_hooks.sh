#!/bin/sh
# Point this clone at the tracked .githooks directory.
set -eu
root=$(git rev-parse --show-toplevel)
hook="$root/.githooks/pre-commit"
[ -f "$hook" ] || { echo "missing $hook" >&2; exit 1; }
git -C "$root" config core.hooksPath .githooks
chmod +x "$hook"
echo "core.hooksPath=.githooks (pre-commit junk check enabled)"
