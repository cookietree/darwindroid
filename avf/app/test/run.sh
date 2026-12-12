#!/usr/bin/env bash
# SPDX-FileCopyrightText: 2026 DarwinDroid contributors
# SPDX-License-Identifier: BSD-2-Clause-Patent
# The OS library's checks that need no tablet (avf/docs/bring-your-own-macos.md), on a Mac or Linux with a JDK and python3:
#
#   avf/app/test/run.sh
#
#   1. avf/disk/check-ipsw.py on made-up restore images (zip files holding only two small plists written here with the version,
#      build and component names of supported-macos.json: nothing of Apple's)
#   2. avf/disk/make-system.sh --dry-run on them: all steps printed for the supported pair, a stop with exit 2 for another build
#   3. avf/disk/system-manifest.py write and check on a made-up system (random bytes as firmware and boot disk, a sparse disk)
#   4. OsLibraryTest: the app's manifest, verdict and import code (Json, OsManifest, OsLibrary) on that system, and the settings'
#      matching of CPU cores and memory to the boot disks that exist (BootDisks)
#   5. GuestDisplayTest: the Display setting (GuestDisplay): the framebuffer a start uses, the picture's fit on the screen, touch
#      and mouse coordinates
set -euo pipefail
HERE=$(cd "$(dirname "$0")" && pwd)
AVF=$(cd "$HERE/.." && cd .. && pwd)
export JAVA_HOME=${JAVA_HOME:-/opt/homebrew/opt/openjdk@21/libexec/openjdk.jdk/Contents/Home}
[ -x "$JAVA_HOME/bin/javac" ] || JAVA_HOME=$(dirname "$(dirname "$(command -v javac)")")
T=$(mktemp -d)
# KEEP=DIR keeps the made-up system (firmware, boot disk, macos.img.gz, manifest.json: about 2 MB, nothing that boots) in DIR, for
# trying the app's import on the tablet without a real system.
trap '[ -z "${KEEP:-}" ] || { rm -rf "$KEEP" && cp -R "$T/system" "$KEEP" && echo "kept the made-up system in $KEEP"; }; rm -rf "$T"' EXIT

python3 - "$T" <<'PY'
import os, plistlib, sys, zipfile
from pathlib import Path
t = Path(sys.argv[1])
def image(name, version, build, device_class, components):
    manifest = {'ProductVersion': version, 'ProductBuildVersion': build, 'SupportedProductTypes': ['Test1,1'],
                'BuildIdentities': [{'Info': {'DeviceClass': device_class, 'Variant': 'Test'}, 'Manifest': {c: {} for c in components}}]}
    with zipfile.ZipFile(t / name, 'w') as archive:
        archive.writestr('BuildManifest.plist', plistlib.dumps(manifest))
        archive.writestr('Restore.plist', plistlib.dumps({'ProductVersion': version, 'ProductBuildVersion': build}))
os_parts = ['OS', 'Cryptex1,SystemOS', 'Cryptex1,AppOS', 'StaticTrustCache', 'Cryptex1,SystemTrustCache', 'Cryptex1,AppTrustCache']
image('os.ipsw', '27.2', '26B8125', 'k114sap', os_parts)
image('kernel.ipsw', '27.2', '26B123', 'vma2macosap', ['KernelCache', 'DeviceTree'])
image('newer.ipsw', '27.3', '26C5', 'k114sap', os_parts)
# A made-up system: 8 MiB + 4 KiB of disk with data in three places (one across a 64 KiB boundary) and a hole at the end.
system = t / 'system'
system.mkdir()
(system / 'edk2-test.fd').write_bytes(os.urandom(200_000))
(system / 'boot.img').write_bytes(os.urandom(70_000) + bytes(1 << 20) + os.urandom(123))
# Two more boot disks, as built for other CPU counts and memory sizes (BootDisks: the settings' choices).
(system / 'boot-c8-m6144.img').write_bytes(os.urandom(50_000))
(system / 'boot-c4-m4096.img').write_bytes(os.urandom(40_000))
with open(t / 'macos.img', 'wb') as disk:
    disk.truncate((8 << 20) + 4096)
    for offset, length in ((0, 5000), (65536 * 3 - 100, 300), (5 << 20, 65536)):
        disk.seek(offset)
        disk.write(os.urandom(length))
PY

echo "== 1. check-ipsw.py"
python3 "$AVF/disk/check-ipsw.py" --json --role os "$T/os.ipsw" > "$T/verdict-os.json"
python3 "$AVF/disk/check-ipsw.py" --json --role kernel "$T/kernel.ipsw" > "$T/verdict-kernel.json"
status=0; python3 "$AVF/disk/check-ipsw.py" "$T/newer.ipsw" > /dev/null || status=$?
[ "$status" -eq 2 ] || { echo "FAIL: check-ipsw.py accepted an unlisted build (exit $status)"; exit 1; }
echo "ok    the supported pair is accepted, another build exits 2"

echo "== 2. make-system.sh --dry-run"
bash -n "$AVF/disk/make-system.sh"
bash "$AVF/disk/make-system.sh" --dry-run --os-ipsw "$T/os.ipsw" --kernel-ipsw "$T/kernel.ipsw" --fdt vm.dtb --firmware edk2-display.fd \
  --user me:secret --timezone Asia/Seoul --gpu-bundle AVFSoftMetal.bundle --trust guest --stage "python3 avf/audio/stage-guest.py guest" \
  "$T/out" > "$T/dry.txt"
for word in check-ipsw.py k27/build.sh make-avf-disk.py stage-avf-disk.py stage-guest.py make-avf-boot.py "system-manifest.py write" "system-manifest.py check"; do
  grep -q -- "$word" "$T/dry.txt" || { echo "FAIL: the dry run does not show $word"; cat "$T/dry.txt"; exit 1; }
done
[ ! -e "$T/out" ] || { echo "FAIL: the dry run wrote to its output directory"; exit 1; }
status=0
bash "$AVF/disk/make-system.sh" --dry-run --os-ipsw "$T/newer.ipsw" --kernel-ipsw "$T/kernel.ipsw" --fdt vm.dtb --firmware f.fd "$T/out" \
  > "$T/dry-refused.txt" 2> "$T/dry-refused.err" || status=$?
[ "$status" -eq 2 ] && ! grep -q "k27/build.sh" "$T/dry-refused.txt" || { echo "FAIL: an unlisted build did not stop make-system.sh (exit $status)"; exit 1; }
echo "ok    every step is printed for the supported pair; another build stops before the build step with exit 2"

echo "== 3. system-manifest.py"
gzip -1 -c "$T/macos.img" > "$T/system/macos.img.gz"
python3 "$AVF/disk/system-manifest.py" write --os-verdict "$T/verdict-os.json" --kernel-verdict "$T/verdict-kernel.json" \
  --firmware edk2-test.fd --boot boot.img --disk "$T/macos.img" --packed macos.img.gz \
  --boot-disk boot-c8-m6144.img --boot-disk boot-c4-m4096.img "$T/system"
python3 "$AVF/disk/system-manifest.py" check "$T/system"
grep -q '"boot_disks"' "$T/system/manifest.json" || { echo "FAIL: --boot-disk did not reach the manifest"; exit 1; }
mv "$T/system/boot-c8-m6144.img" "$T/aside.img"
status=0; python3 "$AVF/disk/system-manifest.py" check "$T/system" > /dev/null || status=$?
mv "$T/aside.img" "$T/system/boot-c8-m6144.img"
[ "$status" -eq 2 ] || { echo "FAIL: a folder without a listed boot disk passed the check (exit $status)"; exit 1; }
status=0
python3 "$AVF/disk/system-manifest.py" write --os-verdict "$T/verdict-kernel.json" --kernel-verdict "$T/verdict-kernel.json" \
  --firmware edk2-test.fd --boot boot.img --disk "$T/macos.img" --packed macos.img.gz "$T/system" 2> /dev/null || status=$?
[ "$status" -ne 0 ] || { echo "FAIL: a kernel-only image was taken for the role os"; exit 1; }
echo "ok    written, checked; a listed boot disk that is missing fails the check; an image that does not fill the role os is not written"

echo "== 4. the app's code (Json, OsManifest, OsLibrary, BootDisks)"
"$JAVA_HOME/bin/javac" -Xlint:-options -d "$T/classes" "$AVF"/app/src/dev/darwindroid/app/{Json,OsManifest,OsLibrary,BootDisks}.java "$HERE/OsLibraryTest.java"
"$JAVA_HOME/bin/java" -cp "$T/classes" dev.darwindroid.app.OsLibraryTest "$T/system" "$AVF/disk/supported-macos.json" "$T/java"

echo "== 5. the Display setting (GuestDisplay: framebuffer, fit on the screen, touch and mouse coordinates)"
"$JAVA_HOME/bin/javac" -Xlint:-options -d "$T/classes" "$AVF"/app/src/dev/darwindroid/app/GuestDisplay.java "$HERE/GuestDisplayTest.java"
"$JAVA_HOME/bin/java" -cp "$T/classes" dev.darwindroid.app.GuestDisplayTest
