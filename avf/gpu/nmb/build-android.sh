#!/usr/bin/env bash
# SPDX-FileCopyrightText: 2026 DarwinDroid contributors
# SPDX-License-Identifier: BSD-2-Clause-Patent
# Phase 0 of the app-as-GPU-renderer path (avf/docs/reports/gpu-app-renderer.md, "Phase 0: how to run"): build, on the WSL host as user
# builder, the NativeMetal bridge with the metal2vulkan runtime as one Android shared library, libnmb.so, for aarch64-linux-android
# with NDK r28c. It also builds libddgpu.so, the DarwinDroid app's remote GPU server (phase 1a), with avf/gpu/remote/build-app-lib.sh, and
# collects the third-party notices of both into OUT/licenses (collect-licenses.py); avf/app/build.sh packages the two libraries and
# the notices.
#
#   bash avf/gpu/nmb/build-android.sh [OUT]   -> OUT/arm64-v8a/{libnmb.so,libddgpu.so} (default OUT /opt/darwindroid/gpu-out-licensed)
#
# Only sources with a licence grant, fetched into $GPU_SRC (default /opt/darwindroid/gpu-src) and reset to the pin plus patches on every
# run (PINS=licensed names this source set; it is the only one, and the variable stays accepted with that value):
#   metal2vulkan 87a869f       the translator and runtime, branch development (steelbrain 0c9db49 plus the fork's changes),
#                                     GPL-2.0-or-later OR LGPL-3.0-or-later (sparse: without the validation corpus)
#   AdrenoMetal bfb49d4        the bridge (bridge/, shaders/; MIT, two cache files GPL-2.0-or-later OR LGPL-3.0-or-later)
#                                     and its runtime patches bridge/patches/0001-0014 and 0096
# Patch order on metal2vulkan: AdrenoMetal 0001-0014, 0096 (upstream scripts/build-adreno-metal-bridge.py), then
# avf/gpu/nmb/patches/licensed-m2v-*.patch. On AdrenoMetal: patches/licensed-bridge-*.patch. Lock: avf/gpu/nmb/licensed.Cargo.lock.
#
# Rust: rustup in ~/.cargo/bin; the pinned nightly and the Android target are installed here when missing. AIR fixtures: llvm-as 21.
# Environment overrides: PINS (licensed only), DD_ROOT, GPU_SRC, ANDROID_NDK, LLVM, ANDROID_API, NMB_RUNTIME_ID, JOBS.
set -euo pipefail
HERE=$(cd "$(dirname "$0")" && pwd)
AVF=$(cd "$HERE/../.." && pwd)
PINS=${PINS:-licensed}
DD_ROOT=${DD_ROOT:-/opt/darwindroid}
SRC=${GPU_SRC:-$DD_ROOT/gpu-src}
NDK=${ANDROID_NDK:-$DD_ROOT/android-ndk}
NDK_REVISION=28.2.13676358
LLVM=${LLVM:-/usr/lib/llvm-21/bin}
API=${ANDROID_API:-34}
TOOLCHAIN=nightly-2026-11-03
TARGET=aarch64-linux-android

say() { printf '== %s\n' "$*"; }
die() { printf 'error: %s\n' "$*" >&2; exit 1; }

[ "$PINS" = licensed ] || die "PINS must be licensed (the only source set), not '$PINS'"
OUT=$(realpath -m "${1:-$DD_ROOT/gpu-out-licensed}")
AM_URL=https://github.com/UniXNU/AdrenoMetal.git
M2V_URL=https://github.com/UniXNU/metal2vulkan.git
M2V_PIN=87a869f7fc4b73265d4812c40d8cccb6a83c7b17
AM_PIN=bfb49d4e7230e03898a51dea0d51c2ba79e69645
AM_PATCHES="0001-runtime-phase1-observation 0002-runtime-obs5-correlation-and-fusion 0003-runtime-opt-b1-dynamic-feedback-loop
            0004-runtime-obs3-manifest-and-inv-im 0005-runtime-opt-fe-state-dedup 0006-runtime-opt-pf-pass-fusion
            0007-runtime-opt-fb-inpass 0008-runtime-m4-6-safety-cpuprof-ic3 0009-runtime-m4-7-cpu-ic3-dontcare
            0010-runtime-m4-8-impw-seed-skip-and-over-gpu-gen 0011-runtime-m4-8-obs3-fast-reject
            0012-runtime-m6-wired-memory-reclaim 0013-runtime-m49-over-seed-audit-fixes
            0014-runtime-m65-compact-descriptor-pool-and-slabs 0096-consumer-worker-start"
M2V=$SRC/metal2vulkan-fork AM=$SRC/AdrenoMetal-licensed EXTRA=$SRC/licensed-files

# ---- toolchain checks ---------------------------------------------------------------------------------------------------------
[ "$(id -u)" -ne 0 ] || die "run as the build user (builder), not root"
BIN=$NDK/toolchains/llvm/prebuilt/linux-x86_64/bin
CLANG=$BIN/$TARGET$API-clang
[ -x "$CLANG" ] || die "$CLANG missing (ANDROID_NDK=$NDK, ANDROID_API=$API)"
ndk_rev=$(sed -n 's/^Pkg.Revision *= *//p' "$NDK/source.properties" 2>/dev/null || true)
[ "$ndk_rev" = "$NDK_REVISION" ] || say "warning: NDK Pkg.Revision is '$ndk_rev', expected $NDK_REVISION"
[ -x "$LLVM/llvm-as" ] || die "$LLVM/llvm-as missing"
export PATH=$HOME/.cargo/bin:$PATH
command -v rustup >/dev/null || die "rustup not found in ~/.cargo/bin (curl -sSf https://sh.rustup.rs | sh -s -- -y --profile minimal)"
# (outputs captured before matching: with pipefail, grep -q closing a pipe early would fail the producer)
toolchains=$(rustup toolchain list)
if ! grep -q "^$TOOLCHAIN-" <<<"$toolchains"; then
  say "installing $TOOLCHAIN with $TARGET"
  rustup toolchain install "$TOOLCHAIN" --profile minimal --target "$TARGET" --no-self-update
fi
targets=$(rustup +"$TOOLCHAIN" target list --installed)
if ! grep -qx "$TARGET" <<<"$targets"; then
  say "adding $TARGET to $TOOLCHAIN"
  rustup target add --toolchain "$TOOLCHAIN" "$TARGET"
fi

# ---- sources --------------------------------------------------------------------------------------------------------------------
# fetch DIR URL PIN [SPARSE-PATTERN...]: a partial clone holding PIN (blobs come at checkout, only those the sparse patterns keep).
fetch() {
  local dir=$1 url=$2 pin=$3; shift 3
  if [ ! -d "$dir/.git" ]; then
    mkdir -p "$dir"
    git -C "$dir" init -q
    git -C "$dir" remote add origin "$url"
    if [ $# -gt 0 ]; then git -C "$dir" sparse-checkout set --no-cone "$@"; fi
  fi
  git -C "$dir" cat-file -e "$pin^{commit}" 2>/dev/null || git -C "$dir" fetch -q --depth 1 --filter=blob:none origin "$pin"
}

# patched DIR PIN PATCH...: DIR's worktree at PIN with the patches applied (to the index too, so files they add are tracked).
# Kept as it is when a stamp of the pin, the patches and the worktree's diff says it already is exactly that (no rebuild);
# otherwise reset to the pin and patched again.
patched() {
  local dir=$1 pin=$2; shift 2
  local want have
  want=$( { echo "$pin"; cat "$@"; } | sha256sum | cut -c1-64)
  have=$(cat "$dir/.git/dd-stamp" 2>/dev/null || true)
  if [ "$(git -C "$dir" rev-parse -q --verify HEAD 2>/dev/null)" = "$pin" ] &&
     [ "$have" = "$want $(git -C "$dir" diff HEAD | sha256sum | cut -c1-64)" ]; then
    say "$(basename "$dir"): at ${pin:0:7} with $# patches (kept)"
    return
  fi
  say "$(basename "$dir"): reset to ${pin:0:7}, applying $# patches"
  git -C "$dir" -c advice.detachedHead=false checkout -q -f --detach "$pin"
  git -C "$dir" reset -q --hard "$pin"
  git -C "$dir" clean -fdq
  local p
  for p in "$@"; do git -C "$dir" apply --index "$p" || die "$p does not apply in $dir"; done
  echo "$want $(git -C "$dir" diff HEAD | sha256sum | cut -c1-64)" > "$dir/.git/dd-stamp"
}

mkdir -p "$SRC" "$OUT/arm64-v8a" "$OUT/symbols" "$OUT/air" "$EXTRA"
say "PINS=$PINS: fetching pinned sources into $SRC"
fetch "$M2V" "$M2V_URL" "$M2V_PIN" '/*' '!/crates/metal2vulkan-validation/corpus/'
fetch "$AM" "$AM_URL" "$AM_PIN"

m2v_patches=()
# AdrenoMetal's recorded runtime patches, read from its git objects at the pin (its worktree is patched below).
for name in $AM_PATCHES; do
  git -C "$AM" show "$AM_PIN:bridge/patches/$name.patch" > "$EXTRA/$name.patch"
  m2v_patches+=("$EXTRA/$name.patch")
done
cp "$HERE/licensed.Cargo.lock" "$EXTRA/Cargo.lock"
m2v_patches+=("$HERE"/patches/licensed-m2v-*.patch)
bridge_patches=("$HERE"/patches/licensed-bridge-*.patch)
patched "$M2V" "$M2V_PIN" "${m2v_patches[@]}"
patched "$AM" "$AM_PIN" "${bridge_patches[@]}"

# ---- AIR fixtures (embedded in libnmb.so by include_bytes!) ----------------------------------------------------------------------
# llvm-as names the module after its input as given: relative names keep this host's paths out of the embedded AIR.
llvm_as_version=$("$LLVM/llvm-as" --version | sed -n 's/.*LLVM version //p')
say "assembling AIR fixtures with llvm-as $llvm_as_version"
(cd "$M2V/crates/metal2vulkan-validation/fixtures/public" &&
  "$LLVM/llvm-as" -o "$OUT/air/runtime_examples.air" examples/runtime_examples.ll &&
  "$LLVM/llvm-as" -o "$OUT/air/function_constant.air" kernel_function_constant_gate_fold.ll)
(cd "$AM" && "$LLVM/llvm-as" -o "$OUT/air/scanout_convert.air" shaders/scanout_convert.ll)
(cd "$AM" && "$LLVM/llvm-as" -o "$OUT/air/ycbcr_convert.air" shaders/ycbcr_convert.ll)

# ---- libnmb.so --------------------------------------------------------------------------------------------------------------------
# A generated package over links to the two trees (as build-adreno-metal-bridge.py), a cdylib named nmb; the crates.io versions come
# from the lock in $EXTRA (cargo --locked), avf/gpu/nmb/licensed.Cargo.lock, which resolves this manifest unchanged (bfb49d4's bridge
# uses sha2 0.10 itself, as upstream's manifest has it, but without the asm feature, whose sha2-asm build script would need a C
# compiler for the target).
C=$OUT/crate
mkdir -p "$C/src"
ln -sfn "$AM" "$C/src/NativeMetal"
ln -sfn "$M2V" "$C/src/metal2vulkan"
cat > "$C/Cargo.toml" <<'EOF'
[package]
name = "native-metal-bridge"
version = "0.1.0"
edition = "2024"
[workspace]
exclude = ["src"]
[lib]
name = "nmb"
crate-type = ["cdylib"]
path = "src/NativeMetal/bridge/NativeMetalBridge.rs"
[dependencies]
metal2vulkan = { path = "src/metal2vulkan/crates/metal2vulkan", features = ["ash"] }
metal2vulkan-runtime = { path = "src/metal2vulkan/crates/metal2vulkan-runtime" }
libc = "0.2"
sha2 = "0.10"
[profile.release]
panic = "unwind"
debug = 1
lto = "fat"
codegen-units = 1
trim-paths = "all"
EOF
cp "$EXTRA/Cargo.lock" "$C/Cargo.lock"

# The runtime id names the shader cache's namespace: as build-adreno-metal-bridge.py derives it, from the translator pin and the
# source tree after every patch (ours included), so a different runtime never reads another's cache entries.
m2v_tree=$(git -C "$M2V" write-tree)
default_runtime_id=$(printf '%s\n%s' "$M2V_PIN" "$m2v_tree" | sha256sum | cut -c1-32)

unset RUSTFLAGS CARGO_ENCODED_RUSTFLAGS
export CARGO_TARGET_AARCH64_LINUX_ANDROID_LINKER=$CLANG
export CARGO_TARGET_AARCH64_LINUX_ANDROID_RUSTFLAGS="-C link-arg=-Wl,-soname,libnmb.so -C link-arg=-Wl,-z,max-page-size=16384"
export CC_aarch64_linux_android=$CLANG AR_aarch64_linux_android=$BIN/llvm-ar
export NMB_RUNTIME_ID=${NMB_RUNTIME_ID:-$default_runtime_id} NMB_COMPONENT_ID=android-darwindroid
export NMB_FIXTURE_AIR=$OUT/air/runtime_examples.air NMB_FC_AIR=$OUT/air/function_constant.air
export NMB_SCANOUT_AIR=$OUT/air/scanout_convert.air NMB_YCBCR_AIR=$OUT/air/ycbcr_convert.air
say "cargo build (release, fat LTO: several minutes; log $OUT/build.log)"
# Cargo reads the .cargo/config.toml of the directory it runs in; both metal2vulkan trees carry one for their own workspace builds
# (a relative rustc-wrapper, -Zthreads), so cargo runs from the generated crate, never from inside a source tree.
cd "$C"
if ! cargo +"$TOOLCHAIN" build --release --locked ${JOBS:+-j "$JOBS"} --manifest-path "$C/Cargo.toml" --target "$TARGET" \
     --target-dir "$OUT/target" > "$OUT/build.log" 2>&1; then
  tail -60 "$OUT/build.log" >&2
  die "cargo build failed (full log $OUT/build.log)"
fi
cp "$OUT/target/$TARGET/release/libnmb.so" "$OUT/symbols/libnmb.so"
"$BIN/llvm-strip" --strip-debug -o "$OUT/arm64-v8a/libnmb.so" "$OUT/symbols/libnmb.so"

# ---- libddgpu.so (the DarwinDroid app's remote GPU server, phase 1a) -------------------------------------------------------------------
ddgpu_info=$(PINS=$PINS DD_ROOT=$DD_ROOT GPU_SRC=$SRC ANDROID_NDK=$NDK ANDROID_API=$API bash "$AVF/gpu/remote/build-app-lib.sh" "$OUT" | tee /dev/stderr | tail -1)

# ---- checks and record --------------------------------------------------------------------------------------------------------
soname=$("$BIN/llvm-readelf" -d "$OUT/arm64-v8a/libnmb.so" | sed -n 's/.*(SONAME).*\[\(.*\)\]/\1/p')
[ "$soname" = libnmb.so ] || die "libnmb.so: SONAME is '$soname'"
undefined=$("$BIN/llvm-nm" -D --undefined-only "$OUT/arm64-v8a/libnmb.so")
! grep -qE 'sys_dcache_flush|mach_' <<<"$undefined" || die "libnmb.so still imports a Darwin symbol: $(grep -E 'sys_dcache_flush|mach_' <<<"$undefined" | tr '\n' ' ')"
defined=$("$BIN/llvm-nm" -D --defined-only "$OUT/arm64-v8a/libnmb.so")
grep -q ' T nmb_selftest$' <<<"$defined" || die "libnmb.so does not export nmb_selftest"
exported=$(grep -c ' T nmb_' <<<"$defined" || true)
{
  echo "built $(date -u +%Y-%m-%dT%H:%M:%SZ), PINS=$PINS"   # (no host name: this file goes into the source archive)
  echo "metal2vulkan $M2V_PIN ($M2V_URL)"
  echo "AdrenoMetal  $AM_PIN ($AM_URL)"
  echo "lock: $(sha256sum "$C/Cargo.lock" | cut -c1-16)"
  echo "patches:"; for p in "${m2v_patches[@]}" "${bridge_patches[@]}"; do echo "  $(sha256sum "$p" | cut -c1-16) $(basename "$p")"; done
  echo "rustc: $(rustc +"$TOOLCHAIN" --version)"
  echo "ndk: $ndk_rev, linker $(basename "$CLANG")"
  echo "llvm-as: $llvm_as_version"
  echo "NMB_RUNTIME_ID=$NMB_RUNTIME_ID"
  echo "libnmb.so: $(stat -c %s "$OUT/arm64-v8a/libnmb.so") bytes, $exported nmb_* exports, NEEDED: $("$BIN/llvm-readelf" -d "$OUT/arm64-v8a/libnmb.so" | sed -n 's/.*(NEEDED).*\[\(.*\)\]/\1/p' | tr '\n' ' ')"
  echo "$ddgpu_info"
} | tee "$OUT/BUILD-INFO.txt"

# ---- third-party notices for the APK (avf/app/build.sh packages OUT/licenses as assets/licenses) ----------------------------------
say "collecting the licence notices"
( cd "$C" && { cargo +"$TOOLCHAIN" metadata --format-version 1 --locked --offline --filter-platform "$TARGET" 2>/dev/null ||
               cargo +"$TOOLCHAIN" metadata --format-version 1 --locked --filter-platform "$TARGET"; } ) > "$OUT/cargo-metadata.json"
patch_args=(); for p in "${m2v_patches[@]}" "${bridge_patches[@]}"; do patch_args+=(--patch "$p"); done
python3 "$HERE/collect-licenses.py" --out "$OUT/licenses" --metadata "$OUT/cargo-metadata.json" --m2v "$M2V" --am "$AM" \
  --rust-doc "$(rustc +"$TOOLCHAIN" --print sysroot)/share/doc/rust" --ndk "$NDK" \
  --m2v-source "$M2V_URL $M2V_PIN" --am-source "$AM_URL $AM_PIN" --lock "$C/Cargo.lock" --toolchain "$TOOLCHAIN" \
  --ndk-revision "${ndk_rev:-unknown}" --runtime-id "$NMB_RUNTIME_ID" --ours "$HERE/patches" \
  --upstream-label "AdrenoMetal ${AM_PIN:0:7}, bridge/patches/" "${patch_args[@]}"
say "done: $OUT/arm64-v8a/libnmb.so and libddgpu.so (unstripped in $OUT/symbols), notices in $OUT/licenses"
echo "next: copy $OUT/arm64-v8a/libnmb.so, libddgpu.so and $OUT/licenses/ to the Mac (avf/app/build.sh: GPU_LIBS=DIR/arm64-v8a, notices from DIR/licenses)"
