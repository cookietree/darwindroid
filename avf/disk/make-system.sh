#!/usr/bin/env bash
# SPDX-FileCopyrightText: 2026 DarwinDroid contributors
# SPDX-License-Identifier: BSD-2-Clause-Patent
# One system for the app's OS library, from the user's own macOS restore images (avf/docs/bring-your-own-macos.md): checks the
# images against avf/disk/supported-macos.json first and stops on one the project is not known to boot, then runs the existing
# steps in order and leaves a folder the app imports (firmware, boot disk, system disk, manifest.json).
#
#   avf/disk/make-system.sh --os-ipsw OS.ipsw --kernel-ipsw KERNEL.ipsw --fdt vm.dtb --firmware edk2-display.fd [options] OUT_DIR
#   avf/disk/make-system.sh --dry-run ...        # the same, printing each step instead of running it
#
# Run on Linux (the WSL host avf/wsl/bootstrap.sh prepared) as the build user, not root. What this script cannot do for you, and
# says so instead of failing somewhere in the middle (the guide has the details):
#   - The build environment: avf/wsl/bootstrap.sh (Docker with the AppleClang container, the macOS-DroidVM checkout at $WS, the
#     xnu and kext sources). x86-64 only. Hours and tens of GB the first time.
#   - The VM's device tree (--fdt): `vm run --dump-device-tree` on the tablet itself (avf/vm/run.sh xnu-fdt, which needs adb), for
#     the VM configuration the app starts. The boot disk's ADT is made from it.
#   - The firmware (--firmware): avf/firmware/build.sh, which is written for a Mac with Homebrew's LLVM.
#   - The guest's own programs (the Metal plugins, sound, network, clipboard, battery): each avf/*/build*.sh, with the same
#     toolchain. Without --gpu-bundle the system has no Metal device and macOS shows no desktop (a console only).
#
# Steps:
#   check    avf/disk/check-ipsw.py --role os / --role kernel on the two images (one image may be given for both)
#   build    avf/k27/build.sh all: patches, boot loaders, the images' parts (inputs), kernel, kexts, kernel collection
#   apfs     avf/disk/build-apfs-ko.sh when $WS/sources/linux-apfs-rw/apfs.ko is missing
#   disk     avf/disk/make-avf-disk.py -> OUT_DIR/work/disk/macos.img (sparse), disk.json
#   stage    avf/disk/stage-avf-disk.py (setup done, time zone, account, Metal plugins), then each --stage command
#   boot     avf/k27/make-avf-boot.py -> OUT_DIR/work/boot/boot.img, for the disk's System volume and the FDT
#   pack     OUT_DIR/ID/: the firmware, boot.img, macos.img.gz (or the sparse macos.img with --no-pack), manifest.json
#            (avf/disk/system-manifest.py write, then its check: what the app will check at import)
#
# Options:
#   --id ID                 the system's id in the library (default macos-VERSION-OSBUILD)
#   --name NAME             the name the app's list shows (default "macOS VERSION")
#   --size-gib N            the APFS container (default 48)
#   --user NAME:PASSWORD    an administrator account, logged in at startup (stage-avf-disk.py --user --auto-login)
#   --timezone ZONE         such as Asia/Seoul (stage-avf-disk.py --timezone)
#   --gpu-bundle BUNDLE     a Metal plugin bundle: staged into /Library/GPUBundles and trusted by the boot disk; may repeat
#   --trust DIR             a directory of guest binaries the boot disk's trust cache must hold (those a --stage command
#                           installs); may repeat
#   --stage 'COMMAND'       a guest stager, run with the disk image's path appended, e.g.
#                           --stage "python3 avf/audio/stage-guest.py /path/to/guest"; may repeat
#   --stage-arg ARG         one more argument for stage-avf-disk.py; may repeat
#   --kernel-arg ARG        one more make-avf-boot.py --kernel-arg; may repeat
#   --guest-extras          everything the project tested together on the tablet, so that a new disk matches it: the guest
#                           programs from their build folders under $WS/out (network avf/net/guest, battery avf/power,
#                           clipboard avf/clip, sound avf/audio, camera avf/camera, each build-guest.sh; the tablet's GPU,
#                           AVFRemoteMetal.bundle and avf-metal-probe of avf/gpu/remote/metal/build-metal.sh), staged and trusted, and the settings stage-avf-disk.py would otherwise need by hand: apsd and audiomxd on
#                           (Music, TV and web sound need them) and WebKit's drawing on the CPU (the guest's WebKit has no Metal
#                           device; with it, pictures with transparency drew wrong, and Safari drew half as fast)
#   --boot-profile CPUS:MIB:FDT  one more boot disk, boot-cCPUS-mMIB.img, made like the main one but from the device tree of a
#                           VM with that many CPUs and that much RAM (vm run --dump-device-tree); the app's settings offer
#                           each combination a system has a boot disk for. The main boot disk (--fdt) counts as the app's
#                           default, 4 cores and 6144 MiB. May repeat. More than 4 CPUs crashed GenieZone on the tablet
#                           (avf/docs/reports/app-settings.md), so test such a profile before keeping it.
#   --skip-build            the kernel collection and inputs are in $WS already (avf/k27/build.sh all was run for these images)
#   --no-pack               keep the system disk as a sparse macos.img instead of macos.img.gz (for a copy that keeps holes)
#   --allow-testing         accept a release the list marks "testing" (the app still refuses to import it)
#   --dry-run               print the steps; only the restore image check runs (it reads two small plists out of each image)
#
# Environment: WS (default /opt/darwindroid/macOS-DroidVM), AVF (default: this repository's avf/).
set -euo pipefail

AVF=${AVF:-$(cd "$(dirname "$0")/.." && pwd)}
WS=${WS:-/opt/darwindroid/macOS-DroidVM}
os_ipsw= kernel_ipsw= fdt= firmware= out= id= name= user= zone=
size_gib=48
dry= skip_build= no_pack= allow_testing= guest_extras=
gpu_bundles=() trusted=() stagers=() stage_args=() kernel_args=() profiles=()

usage() { sed -n '3,8p' "$0" | sed 's/^# \{0,1\}//' >&2; exit 1; }
need() { [ $# -ge 2 ] || { echo "make-system: $1 needs a value" >&2; exit 1; }; }
while [ $# -gt 0 ]; do
  case $1 in
    --os-ipsw) need "$@"; os_ipsw=$2; shift 2 ;;
    --kernel-ipsw) need "$@"; kernel_ipsw=$2; shift 2 ;;
    --fdt) need "$@"; fdt=$2; shift 2 ;;
    --firmware) need "$@"; firmware=$2; shift 2 ;;
    --id) need "$@"; id=$2; shift 2 ;;
    --name) need "$@"; name=$2; shift 2 ;;
    --size-gib) need "$@"; size_gib=$2; shift 2 ;;
    --user) need "$@"; user=$2; shift 2 ;;
    --timezone) need "$@"; zone=$2; shift 2 ;;
    --gpu-bundle) need "$@"; gpu_bundles+=("$2"); shift 2 ;;
    --trust) need "$@"; trusted+=("$2"); shift 2 ;;
    --stage) need "$@"; stagers+=("$2"); shift 2 ;;
    --stage-arg) need "$@"; stage_args+=("$2"); shift 2 ;;
    --kernel-arg) need "$@"; kernel_args+=("$2"); shift 2 ;;
    --guest-extras) guest_extras=1; shift ;;
    --boot-profile) need "$@"; profiles+=("$2"); shift 2 ;;
    --skip-build) skip_build=1; shift ;;
    --no-pack) no_pack=1; shift ;;
    --allow-testing) allow_testing=1; shift ;;
    --dry-run) dry=1; shift ;;
    -h|--help) usage ;;
    -*) echo "make-system: unknown option $1" >&2; usage ;;
    *) [ -z "$out" ] || usage; out=$1; shift ;;
  esac
done
[ -n "$os_ipsw" ] && [ -n "$fdt" ] && [ -n "$firmware" ] && [ -n "$out" ] || usage
kernel_ipsw=${kernel_ipsw:-$os_ipsw}   # one image for both roles, if a release's list entry allows it
for profile in ${profiles[@]+"${profiles[@]}"}; do
  [[ $profile =~ ^([1-9][0-9]?):([1-9][0-9]{2,4}):(.+)$ ]] ||
    { echo "make-system: --boot-profile $profile: give CPUS:MIB:FDT, e.g. 4:4096:vm-c4-m4096.dtb" >&2; exit 1; }
  [ "${BASH_REMATCH[2]}" -le 6144 ] || { echo "make-system: --boot-profile $profile: GenieZone gives a VM at most 6144 MiB" >&2; exit 1; }
done
# --guest-extras: the guest programs (stager, build folder) and the settings the tablet runs with (avf/README.md: gp45c for apsd
# and audiomxd, gp55 for WebKit's drawing).
if [ -n "$guest_extras" ]; then
  extras=(
    "python3 $AVF/net/guest/stage-ddnetd.py $WS/out/avf-net/guest/ddnetd|$WS/out/avf-net/guest|avf/net/guest/build-guest.sh"
    "python3 $AVF/power/stage-guest.py $WS/out/avf-power/guest/ddpowerd|$WS/out/avf-power/guest|avf/power/build-guest.sh"
    "python3 $AVF/clip/stage-guest.py $WS/out/avf-clip/guest|$WS/out/avf-clip/guest|avf/clip/build-guest.sh"
    "python3 $AVF/audio/stage-guest.py $WS/out/avf-audio/guest|$WS/out/avf-audio/guest|avf/audio/build-guest.sh"
    "python3 $AVF/camera/stage-guest.py $WS/out/avf-camera/guest|$WS/out/avf-camera/guest|avf/camera/build-guest.sh"
    "python3 $AVF/gpu/remote/stage-guest.py $WS/out/avf-gpu/metal/AVFRemoteMetal.bundle $WS/out/avf-gpu/metal/avf-metal-probe|$WS/out/avf-gpu/metal|avf/gpu/remote/metal/build-metal.sh"
  )
  for extra in "${extras[@]}"; do
    IFS='|' read -r command folder builder <<<"$extra"
    if [ -z "$dry" ] && [ ! -d "$folder" ]; then
      echo "make-system: --guest-extras: $folder is missing: run $builder first" >&2
      exit 1
    fi
    stagers+=("$command")
    trusted+=("$folder")
  done
  stage_args+=(--enable-job com.apple.apsd --enable-job com.apple.audiomxd
               --default .GlobalPreferences:WebKitDebugAcceleratedDrawingEnabled=false
               --default .GlobalPreferences:WebKit2.AcceleratedDrawingEnabled=false)
fi

step() { printf '\n== %s\n' "$*"; }
# Prints the command, and runs it unless this is a dry run.
run() {
  printf '+'; printf ' %q' "$@"; printf '\n'
  [ -n "$dry" ] || "$@"
}

work=$out/work
[ -n "$dry" ] || mkdir -p "$work"

# ---- check: before anything is built. An image the list does not name stops here (exit 2), an unreadable one too (exit 1).
step "check: the restore images against avf/disk/supported-macos.json"
checked=1
check_image() {   # ROLE IMAGE
  local status=0 flags=(--role "$1")
  [ -z "$allow_testing" ] || flags+=(--allow-testing)
  printf '+ python3 %q' "$AVF/disk/check-ipsw.py"; printf ' %q' "${flags[@]}" "$2"; printf '\n'
  if [ ! -e "$2" ]; then
    if [ -n "$dry" ]; then
      echo "  (dry run: $2 is not there, so the check did not run)"
      checked=
      return 0
    fi
    echo "make-system: $2: no such file" >&2
    exit 1
  fi
  python3 "$AVF/disk/check-ipsw.py" "${flags[@]}" "$2" || status=$?
  if [ "$status" -ne 0 ]; then
    echo "make-system: stopped: this restore image cannot be used for the role $1 (check-ipsw.py exit $status)." >&2
    echo "make-system: the builds this project boots are listed in avf/disk/supported-macos.json; see avf/docs/bring-your-own-macos.md" >&2
    exit "$status"
  fi
  # The verdict as JSON, for the manifest.
  [ -n "$dry" ] || python3 "$AVF/disk/check-ipsw.py" --json "${flags[@]}" "$2" > "$work/verdict-$1.json"
}
check_image os "$os_ipsw"
check_image kernel "$kernel_ipsw"

if [ -z "$dry" ]; then
  [ "$(uname -s)" = Linux ] || { echo "make-system: the build runs on Linux (WSL); on this system only --dry-run works" >&2; exit 1; }
  [ "$(id -u)" -ne 0 ] || { echo "make-system: run as the build user, not root (avf/wsl/bootstrap.sh says why)" >&2; exit 1; }
  [ -d "$WS/scripts" ] || { echo "make-system: $WS is not a macOS-DroidVM checkout: run avf/wsl/bootstrap.sh first" >&2; exit 1; }
  for file in "$fdt" "$firmware" ${gpu_bundles[@]+"${gpu_bundles[@]}"} ${trusted[@]+"${trusted[@]}"}; do
    [ -e "$file" ] || { echo "make-system: $file: no such file" >&2; exit 1; }
  done
fi

# ---- build: the kernel collection for these images. "inputs" takes the images' parts as macOS-DroidVM's product profile
# (avf/k27/product-avf.json and the checkout's configs/macos-*.json) describes them; where it looks for the image files is that
# tool's own matter (the guide, "Open points"), not something this script changes.
step "build: kernel, kexts and kernel collection (avf/k27/build.sh)"
if [ -n "$skip_build" ]; then
  echo "(skipped: --skip-build)"
else
  run env AVF="$AVF" WS="$WS" bash "$AVF/k27/build.sh" all
fi

step "apfs: the APFS driver for this Linux kernel"
if [ -z "$dry" ] && [ -f "$WS/sources/linux-apfs-rw/apfs.ko" ]; then
  echo "have  $WS/sources/linux-apfs-rw/apfs.ko"
else
  [ -z "$dry" ] || echo "(only when $WS/sources/linux-apfs-rw/apfs.ko is missing)"
  run env WS="$WS" bash "$AVF/disk/build-apfs-ko.sh"
fi

# ---- disk: made once. A second run keeps it (stage and boot run again; both replace what they wrote before).
step "disk: the APFS system disk (avf/disk/make-avf-disk.py; sudo for losetup and mount)"
image=$work/disk/macos.img
if [ -z "$dry" ] && [ -f "$image" ] && [ -f "$work/disk/disk.json" ]; then
  echo "have  $image (remove $work/disk to build it again)"
else
  [ -n "$dry" ] || rm -f "$image"   # a disk without its disk.json is one an earlier run did not finish
  run env WS="$WS" python3 "$AVF/disk/make-avf-disk.py" --size-gib "$size_gib" "$work/disk"
fi

step "stage: settings and the guest's programs into the Data volume (avf/disk/stage-avf-disk.py)"
stage=(--setup-done)
[ -z "$zone" ] || stage+=(--timezone "$zone")
[ -z "$user" ] || stage+=(--user "$user" --auto-login)
for bundle in ${gpu_bundles[@]+"${gpu_bundles[@]}"}; do stage+=(--gpu-bundle "$bundle"); done
stage+=(${stage_args[@]+"${stage_args[@]}"})
run env WS="$WS" python3 "$AVF/disk/stage-avf-disk.py" "${stage[@]}" "$image"
for command in ${stagers[@]+"${stagers[@]}"}; do
  # A stager is a whole command line of the user's (words split as the shell would), with the image as its last argument.
  # shellcheck disable=SC2086
  run env WS="$WS" $command "$image"
done
[ ${#gpu_bundles[@]} -gt 0 ] || echo "note: no --gpu-bundle: this system has no Metal device, so macOS will show no desktop"

# ---- boot: the ADT holds the System volume's UUID, so this boot disk belongs to this macos.img and to no other.
step "boot: the boot disk for this system disk and this tablet's VM (avf/k27/make-avf-boot.py)"
if [ -n "$dry" ]; then
  root_uuid='<the System volume UUID from work/disk/disk.json>'
else
  root_uuid=$(python3 -c 'import json, sys; print(json.load(open(sys.argv[1]))["system"]["uuid"])' "$work/disk/disk.json")
fi
boot=(--workspace "$WS" --fdt "$fdt" --output "$work/boot" --root-uuid "$root_uuid" --cpu-regs all --display)
for bundle in ${gpu_bundles[@]+"${gpu_bundles[@]}"} ${trusted[@]+"${trusted[@]}"}; do boot+=(--gpu-bundle "$bundle"); done
for arg in ${kernel_args[@]+"${kernel_args[@]}"}; do boot+=(--kernel-arg "$arg"); done
run python3 "$AVF/k27/make-avf-boot.py" "${boot[@]}"
# The further boot disks: the same arguments, another VM's device tree. Each is its own folder under work/.
for profile in ${profiles[@]+"${profiles[@]}"}; do
  [[ $profile =~ ^([0-9]+):([0-9]+):(.+)$ ]]
  cpus=${BASH_REMATCH[1]} mib=${BASH_REMATCH[2]} profile_fdt=${BASH_REMATCH[3]}
  [ -n "$dry" ] || [ -e "$profile_fdt" ] || { echo "make-system: $profile_fdt: no such file" >&2; exit 1; }
  step "boot: boot-c$cpus-m$mib.img for a VM with $cpus CPUs and $mib MiB ($profile_fdt)"
  profile_boot=()
  for arg in "${boot[@]}"; do profile_boot+=("$arg"); done
  for i in "${!profile_boot[@]}"; do
    case ${profile_boot[$i]} in
      --fdt) profile_boot[$((i + 1))]=$profile_fdt ;;
      --output) profile_boot[$((i + 1))]=$work/boot-c$cpus-m$mib ;;
    esac
  done
  run python3 "$AVF/k27/make-avf-boot.py" "${profile_boot[@]}"
done

# ---- pack: the folder the app imports. The disk goes as a gzip by default: adb, MTP and FAT/exFAT drives do not keep a sparse
# file's holes, and the app leaves them out again when it unpacks (OsLibrary.copySparse).
if [ -n "$dry" ]; then
  [ -n "$id" ] || id='macos-VERSION-OSBUILD'
else
  [ -n "$id" ] || id=$(python3 -c 'import json, sys; v = json.load(open(sys.argv[1])); print("macos-%s-%s" % (v["product_version"], v["build"]))' "$work/verdict-os.json")
fi
system=$out/$id
step "pack: $system"
run mkdir -p "$system"
run cp "$firmware" "$system/$(basename "$firmware")"
run cp "$work/boot/boot.img" "$system/boot.img"
manifest=(write --os-verdict "$work/verdict-os.json" --kernel-verdict "$work/verdict-kernel.json"
          --firmware "$(basename "$firmware")" --boot boot.img --id "$id")
for profile in ${profiles[@]+"${profiles[@]}"}; do
  [[ $profile =~ ^([0-9]+):([0-9]+): ]]
  disk=boot-c${BASH_REMATCH[1]}-m${BASH_REMATCH[2]}.img
  run cp "$work/boot-c${BASH_REMATCH[1]}-m${BASH_REMATCH[2]}/boot.img" "$system/$disk"
  manifest+=(--boot-disk "$disk")
done
[ -z "$name" ] || manifest+=(--name "$name")
if [ -n "$no_pack" ]; then
  run cp --sparse=always "$image" "$system/macos.img"
  manifest+=(--disk "$system/macos.img")
else
  printf '+ gzip -1 -c %q > %q\n' "$image" "$system/macos.img.gz"
  [ -n "$dry" ] || gzip -1 -c "$image" > "$system/macos.img.gz"
  manifest+=(--disk "$image" --packed macos.img.gz)
fi
run python3 "$AVF/disk/system-manifest.py" "${manifest[@]}" "$system"
check=(check)
[ -z "$allow_testing" ] || check+=(--allow-testing)
run python3 "$AVF/disk/system-manifest.py" "${check[@]}" "$system"

step "done"
[ -z "$dry" ] || echo "(dry run: nothing was built${checked:+; the restore images were checked})"
cat <<EOF
The system is in $system. It holds macOS: keep it to yourself; do not publish or share it.
Bring the folder to the tablet and import it in the app (Settings > macOS > "Import a system…", or the first start):
  adb push $system /sdcard/Android/data/dev.darwindroid.app/files/import/      then "Import what adb pushed"
  or copy the folder to the tablet's storage or a USB drive              then "Import from a folder"
EOF
