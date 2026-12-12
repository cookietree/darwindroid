#!/usr/bin/env bash
# SPDX-FileCopyrightText: 2026 DarwinDroid contributors
# SPDX-License-Identifier: BSD-2-Clause-Patent
# The source archive that goes beside a released APK for its libnmb.so (LGPL-3.0-or-later for the metal2vulkan part): the two trees
# exactly as build-android.sh built them (the pinned commits with every patch applied), the generated Cargo.toml and the lock, the
# patches and scripts of avf/gpu/nmb, and the notices build-android.sh wrote. Run after build-android.sh, with the same OUT:
#
#   bash avf/gpu/nmb/source-archive.sh [OUT]   -> OUT/libnmb-source-RUNTIME.tar.gz (default OUT /opt/darwindroid/gpu-out-licensed)
#
# RUNTIME is the first 12 characters of the NMB_RUNTIME_ID in OUT/BUILD-INFO.txt, which names the patched metal2vulkan tree. The
# archive leaves out the git directories and build output; the file dates and owners are fixed, so the same trees give the same tar.
# Environment overrides: DD_ROOT, GPU_SRC.
set -euo pipefail
HERE=$(cd "$(dirname "$0")" && pwd)
DD_ROOT=${DD_ROOT:-/opt/darwindroid}
SRC=${GPU_SRC:-$DD_ROOT/gpu-src}
OUT=$(realpath -m "${1:-$DD_ROOT/gpu-out-licensed}")
die() { printf 'error: %s\n' "$*" >&2; exit 1; }

[ -f "$OUT/BUILD-INFO.txt" ] || die "$OUT/BUILD-INFO.txt missing: run avf/gpu/nmb/build-android.sh $OUT first"
[ -f "$OUT/licenses/SOURCE-AND-RELINKING.txt" ] || die "$OUT/licenses/SOURCE-AND-RELINKING.txt missing (build-android.sh did not finish)"
runtime=$(sed -n 's/^NMB_RUNTIME_ID=//p' "$OUT/BUILD-INFO.txt")
[ -n "$runtime" ] || die "no NMB_RUNTIME_ID in $OUT/BUILD-INFO.txt"
for tree in metal2vulkan-fork AdrenoMetal-licensed; do
  [ -f "$SRC/$tree/.git/dd-stamp" ] || die "$SRC/$tree was not patched by build-android.sh"
done
# The trees must still be what the libraries were built from: build-android.sh's stamp holds the diff against the pin.
for tree in metal2vulkan-fork AdrenoMetal-licensed; do
  stamp=$(cut -d' ' -f2 "$SRC/$tree/.git/dd-stamp")
  [ "$(git -C "$SRC/$tree" diff HEAD | sha256sum | cut -c1-64)" = "$stamp" ] ||
    die "$SRC/$tree changed after build-android.sh patched it: run build-android.sh again"
done

name=libnmb-source-${runtime:0:12}
stage=$(mktemp -d)
trap 'rm -rf "$stage"' EXIT
mkdir -p "$stage/$name"
cp "$OUT/licenses/SOURCE-AND-RELINKING.txt" "$OUT/licenses/README.txt" "$OUT/BUILD-INFO.txt" "$stage/$name/"
mkdir -p "$stage/$name/crate"
cp "$OUT/crate/Cargo.toml" "$OUT/crate/Cargo.lock" "$stage/$name/crate/"
cat > "$stage/$name/ARCHIVE.txt" <<EOF
The source of libnmb.so as built for the DarwinDroid app (runtime $runtime).

  metal2vulkan/        the pinned metal2vulkan commit with the patches of SOURCE-AND-RELINKING.txt applied
  AdrenoMetal/         the pinned AdrenoMetal commit with the patches of SOURCE-AND-RELINKING.txt applied
  crate/               the package that links the two into libnmb.so (crate/src/NativeMetal is AdrenoMetal/,
                       crate/src/metal2vulkan is metal2vulkan/) and its lock file
  avf-gpu-nmb/         avf/gpu/nmb of the DarwinDroid source: build-android.sh, the patches, collect-licenses.py
  BUILD-INFO.txt       what build-android.sh recorded: pins, patch hashes, toolchain, NDK, sizes
  README.txt, SOURCE-AND-RELINKING.txt   the notices packaged in the APK

To rebuild from these trees instead of fetching them, put metal2vulkan/ and AdrenoMetal/ where crate/src expects them and run
cargo as build-android.sh does (its "libnmb.so" section), or run build-android.sh, which fetches the same commits.
EOF
tar -c --sort=name --owner=0 --group=0 --numeric-owner --mtime='2026-01-01 00:00:00Z' --exclude-vcs --exclude=target \
    --transform "s|^metal2vulkan-fork|$name/metal2vulkan|;s|^AdrenoMetal-licensed|$name/AdrenoMetal|;s|^nmb|$name/avf-gpu-nmb|" \
    -C "$SRC" metal2vulkan-fork AdrenoMetal-licensed \
    -C "$HERE/.." nmb \
    -C "$stage" "$name" | gzip -n -9 > "$OUT/$name.tar.gz"
echo "$OUT/$name.tar.gz: $(stat -c %s "$OUT/$name.tar.gz") bytes, sha256 $(sha256sum "$OUT/$name.tar.gz" | cut -c1-64)"
