#!/usr/bin/env bash
# SPDX-FileCopyrightText: 2026 DarwinDroid contributors
# SPDX-License-Identifier: BSD-2-Clause-Patent
# Build the DarwinDroid app (avf/app/README.md) without Gradle: javac, d8, aapt2, apksigner.
#
#   brew install openjdk@21 && brew install --cask android-commandlinetools
#   sdkmanager --sdk_root=$HOME/Library/Android/sdk "build-tools;37.0.0" "platforms;android-36"
#   avf/app/build.sh                 # -> $AVF_WORK/darwindroid.apk (default avf/out)
#
# Native libraries for the remote GPU server (intent extra gpuserver, RemoteGpu.java): libnmb.so and libddgpu.so, built on the WSL host
# by avf/gpu/nmb/build-android.sh and copied to $GPU_LIBS (default $AVF_WORK/gpu/arm64-v8a). Packaged in lib/arm64-v8a/, stored
# uncompressed and 16 KiB page aligned (the manifest keeps them unextracted), when both are there; with GPU_LIBS set they must be.
# Their third-party notices (build-android.sh's OUT/licenses, copied to $GPU_LICENSES, default GPU_LIBS/../licenses) go into
# assets/licenses/ and are required with the libraries. Without the libraries the APK is as before and gpuserver only reports that the
# library is missing.
set -euo pipefail
HERE=$(cd "$(dirname "$0")" && pwd)
OUT=${AVF_WORK:-$HERE/../out}
SDK=${ANDROID_HOME:-$HOME/Library/Android/sdk}
BT=$SDK/build-tools/${BUILD_TOOLS:-37.0.0}
JAR=$SDK/platforms/${PLATFORM:-android-36}/android.jar
export JAVA_HOME=${JAVA_HOME:-/opt/homebrew/opt/openjdk@21/libexec/openjdk.jdk/Contents/Home}
JAVAC="$JAVA_HOME/bin/javac"
[ -f "$JAR" ] || { echo "error: $JAR missing" >&2; exit 1; }
[ -x "$BT/d8" ] || { echo "error: $BT/d8 missing" >&2; exit 1; }
LIBS=${GPU_LIBS:-$OUT/gpu/arm64-v8a}
native=
if [ -f "$LIBS/libnmb.so" ] && [ -f "$LIBS/libddgpu.so" ]; then
  native=1
elif [ -n "${GPU_LIBS:-}" ]; then
  echo "error: $GPU_LIBS needs libnmb.so and libddgpu.so (avf/gpu/nmb/build-android.sh on WSL)" >&2; exit 1
fi
NOTICES=${GPU_LICENSES:-$LIBS/../licenses}
if [ -n "$native" ] && [ ! -f "$NOTICES/README.txt" ]; then
  echo "error: the notices for libnmb.so are missing: copy build-android.sh's OUT/licenses/ from WSL to $NOTICES (or set GPU_LICENSES)" >&2
  exit 1
fi

mkdir -p "$OUT"
B=$OUT/app-build
rm -rf "$B" && mkdir -p "$B/stubs" "$B/classes" "$B/dex" "$B/native/lib/arm64-v8a" "$B/assets"

# The hidden AVF classes: compiled only to compile against; the device's boot class path has the real ones.
"$JAVAC" -source 17 -target 17 -nowarn -classpath "$JAR" -d "$B/stubs" $(find "$HERE/stubs" -name '*.java')
"$JAVAC" -source 17 -target 17 -Xlint:-options -classpath "$JAR:$B/stubs" -d "$B/classes" $(find "$HERE/src" -name '*.java')
"$BT/d8" --release --min-api 34 --lib "$JAR" --classpath "$B/stubs" --output "$B/dex" $(find "$B/classes" -name '*.class')

# The builds the OS library accepts (OsLibraryActivity, avf/docs/bring-your-own-macos.md): the list avf/disk/check-ipsw.py reads,
# copied so that the app and the host tool cannot disagree. Version and build strings only, no Apple material.
cp "$HERE/../disk/supported-macos.json" "$B/assets/supported-macos.json"
assets=(-A "$B/assets")
# The project's licence and third-party notices go with every APK; the native libraries' own notices join them below.
mkdir -p "$B/assets/licenses"
cp "$HERE/../../LICENSE" "$HERE/../../THIRD_PARTY_NOTICES.md" "$B/assets/licenses/"
if [ -n "$native" ]; then
  cp -R "$NOTICES/." "$B/assets/licenses/"
fi
# The launcher icon (res/, written by make-icon.py).
rm -rf "$B/res.zip"
"$BT/aapt2" compile --dir "$HERE/res" -o "$B/res.zip"
"$BT/aapt2" link -o "$B/unsigned.apk" -I "$JAR" --manifest "$HERE/AndroidManifest.xml" --min-sdk-version 34 --target-sdk-version 35 \
  ${assets[@]+"${assets[@]}"} "$B/res.zip"
(cd "$B/dex" && zip -q -j "$B/unsigned.apk" classes.dex)
if [ -n "$native" ]; then
  cp "$LIBS/libnmb.so" "$LIBS/libddgpu.so" "$B/native/lib/arm64-v8a/"
  (cd "$B/native" && zip -q -0 -r "$B/unsigned.apk" lib)
  "$BT/zipalign" -f -P 16 4 "$B/unsigned.apk" "$B/aligned.apk"
  "$BT/zipalign" -c -P 16 4 "$B/aligned.apk"
  echo "app: packaged libnmb.so and libddgpu.so from $LIBS, notices from $NOTICES as assets/licenses/"
else
  "$BT/zipalign" -f -p 4 "$B/unsigned.apk" "$B/aligned.apk"
fi
# The guest's network (NetBridge.java, avf/net; avf/docs/reports/network-bridge.md): libddnet.so, built on the WSL host by
# avf/net/app/build-app-lib.sh and copied to $NET_LIBS (default $AVF_WORK/net/arm64-v8a). Our code only, so no notices. Stored
# uncompressed and 16 KiB page aligned like the GPU libraries; without it the APK is as before and NetBridge reports the missing library.
NET_LIB=${NET_LIBS:-$OUT/net/arm64-v8a}/libddnet.so
if [ -f "$NET_LIB" ]; then
  rm -rf "$B/net" && mkdir -p "$B/net/lib/arm64-v8a" && cp "$NET_LIB" "$B/net/lib/arm64-v8a/"
  (cd "$B/net" && zip -q -0 -r "$B/aligned.apk" lib)
  "$BT/zipalign" -f -P 16 4 "$B/aligned.apk" "$B/aligned-net.apk"
  "$BT/zipalign" -c -P 16 4 "$B/aligned-net.apk"
  mv "$B/aligned-net.apk" "$B/aligned.apk"
  echo "app: packaged libddnet.so from $(dirname "$NET_LIB")"
elif [ -n "${NET_LIBS:-}" ]; then
  echo "error: $NET_LIBS/libddnet.so missing (avf/net/app/build-app-lib.sh on WSL)" >&2; exit 1
fi

# Signing: the debug key by default (made on first use). A release key: DARWINDROID_KEYSTORE=FILE, DARWINDROID_KEY_ALIAS=NAME and the
# passwords in DARWINDROID_KS_PASS / DARWINDROID_KEY_PASS (apksigner's forms: pass:TEXT, env:NAME, file:PATH). Keep a release keystore out of
# the tree (.gitignore refuses *.keystore and *.jks): an APK signed with another key installs only after the old app is removed.
KS=${DARWINDROID_KEYSTORE:-$HOME/.android/debug.keystore}
if [ -z "${DARWINDROID_KEYSTORE:-}" ] && [ ! -f "$KS" ]; then
  mkdir -p "$(dirname "$KS")"
  "$JAVA_HOME/bin/keytool" -genkeypair -keystore "$KS" -storepass android -keypass android -alias androiddebugkey \
    -keyalg RSA -keysize 2048 -validity 10000 -dname "CN=Android Debug,O=Android,C=US" >/dev/null 2>&1
fi
[ -f "$KS" ] || { echo "error: keystore $KS missing" >&2; exit 1; }
# Without DARWINDROID_KEY_PASS apksigner tries the keystore password for the key (a PKCS12 store has one password for both).
keypass=(--key-pass "${DARWINDROID_KEY_PASS:-pass:android}")
[ -z "${DARWINDROID_KS_PASS:-}" ] || [ -n "${DARWINDROID_KEY_PASS:-}" ] || keypass=()
"$BT/apksigner" sign --ks "$KS" --ks-pass "${DARWINDROID_KS_PASS:-pass:android}" ${keypass[@]+"${keypass[@]}"} \
  --ks-key-alias "${DARWINDROID_KEY_ALIAS:-androiddebugkey}" --out "$OUT/darwindroid.apk" "$B/aligned.apk"
echo "app: $OUT/darwindroid.apk"
