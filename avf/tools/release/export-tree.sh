#!/usr/bin/env bash
# SPDX-FileCopyrightText: 2026 DarwinDroid contributors
# SPDX-License-Identifier: BSD-2-Clause-Patent
# Copy exactly the files this repository publishes (what git tracks plus untracked files .gitignore does not exclude) into a new
# directory, make it a fresh git repository with nothing committed, and check it:
#
#   avf/tools/release/export-tree.sh DEST
#
# Checks: check-publishable.py (private paths, addresses, binaries, Apple disassembly; extra patterns from $PUBLISH_DENY) and,
# when `reuse` is on PATH, `reuse lint`. DEST must not exist. Nothing is committed or pushed: review DEST, then commit there.
set -euo pipefail
[ $# -eq 1 ] || { echo "usage: $0 DEST" >&2; exit 2; }
DEST=$1
[ ! -e "$DEST" ] || { echo "error: $DEST exists" >&2; exit 1; }
ROOT=$(git -C "$(dirname "$0")" rev-parse --show-toplevel)
LIST=$(mktemp)
trap 'rm -f "$LIST"' EXIT
{ git -C "$ROOT" ls-files -z; git -C "$ROOT" ls-files -z --others --exclude-standard; } | tr '\0' '\n' | sort -u > "$LIST"
mkdir -p "$DEST"
rsync -a --files-from="$LIST" "$ROOT/" "$DEST/"
git -C "$DEST" init -q
echo "export: $(wc -l < "$LIST" | tr -d ' ') files in $DEST"
python3 -I "$DEST/avf/tools/release/check-publishable.py" --root "$DEST"   # the copy, so it skips itself
if command -v reuse >/dev/null; then
  (cd "$DEST" && reuse lint)
else
  echo "export: reuse not on PATH, licence lint skipped (pip install reuse)"
fi
