#!/bin/bash
# SPDX-FileCopyrightText: 2026 DarwinDroid contributors
# SPDX-License-Identifier: BSD-2-Clause-Patent
# tablet-share [--notify] FILE...: sends files to a nearby iPhone, iPad, Mac or Galaxy device through the tablet's Quick Share
# (avf/docs/reports/tablet-files.md). The files must be in the tablet's folder: those already under /Volumes/Tablet go as they are,
# others are copied to /Volumes/Tablet/Download/From Mac/ first (a folder as a .zip). Then the DarwinDroid app is asked (POST /share to
# the gateway's port 8080, avf/net/app/ddnet.c) to open Quick Share on them, or Android's share sheet if Quick Share does not take
# them; pick the device on the tablet's screen. Prints the app's answer; --notify (the Finder Quick Action "Send with tablet (Quick
# Share)") shows it as a notification, and a problem as an alert. Files that arrive on the tablet by Quick Share land in its
# Download folder (/Volumes/Tablet/Download, usually in "Quick Share" there).
#
# stage-ddnetd.py installs this as /usr/local/bin/tablet-share. TABLET_MNT and TABLET_URL override the folder and the address (tests).
set -u
MNT=${TABLET_MNT:-/Volumes/Tablet}
URL=${TABLET_URL:-http://10.0.2.2:8080/share}
OUTBOX="Download/From Mac"
export PATH=/usr/bin:/bin:/usr/sbin:/sbin
notify=
[ "${1:-}" = --notify ] && { notify=1; shift; }

say() {   # say TITLE TEXT: to stdout, and as a notification with --notify
    echo "$2"
    [ -n "$notify" ] && osascript -e 'on run argv' -e 'display notification (item 2 of argv) with title (item 1 of argv)' \
        -e 'end run' "$1" "$2" >/dev/null 2>&1
    return 0
}
fail() {
    echo "tablet-share: $*" >&2
    [ -n "$notify" ] && osascript -e 'on run argv' -e 'display alert "Send with tablet (Quick Share)" message (item 1 of argv) as warning' \
        -e 'end run' "$*" >/dev/null 2>&1
    exit 1
}

[ $# -gt 0 ] || fail "usage: tablet-share [--notify] FILE..."
mount | grep -q " on $MNT (nfs" || [ -n "${TABLET_MNT:-}" ] ||
    fail "the tablet's folder is not mounted at $MNT. Is DarwinDroid's All files access on (Settings, or the app's Files button)? /var/log/darwindroid-tablet-mount.log says more."

# a name not taken in DIR, unless the file there is the same as SOURCE (sending a file again reuses its copy)
free_name() {   # free_name DIR NAME SOURCE
    local n=$2 i=2
    while [ -e "$1/$n" ]; do
        [ -f "$1/$n" ] && [ -f "$3" ] && cmp -s "$1/$n" "$3" && break
        case $2 in
            ?*.*) n="${2%.*} $i.${2##*.}" ;;
            *) n="$2 $i" ;;
        esac
        i=$((i + 1))
    done
    printf '%s' "$n"
}

list=$(mktemp -t tablet-share) || fail "no temporary file"
trap 'rm -f "$list" "$list.zip"' EXIT
for f in "$@"; do
    case $f in /*) ;; *) f=$PWD/$f ;; esac
    [ -e "$f" ] || fail "$f: no such file"
    if [ -f "$f" ] && [ "${f#"$MNT"/}" != "$f" ]; then
        rel=${f#"$MNT"/}
    else
        mkdir -p "$MNT/$OUTBOX" || fail "cannot make $MNT/$OUTBOX"
        base=$(basename "$f")
        if [ -d "$f" ]; then   # a folder (or a package) goes as one .zip
            ditto -c -k --sequesterRsrc --keepParent "$f" "$list.zip" 2>/dev/null || fail "$f: cannot zip it"
            name=$(free_name "$MNT/$OUTBOX" "$base.zip" "$list.zip")
            [ -e "$MNT/$OUTBOX/$name" ] || cp -X "$list.zip" "$MNT/$OUTBOX/$name" || fail "$f: cannot copy it to the tablet"
            rm -f "$list.zip"
        else
            name=$(free_name "$MNT/$OUTBOX" "$base" "$f")
            [ -e "$MNT/$OUTBOX/$name" ] || cp -X "$f" "$MNT/$OUTBOX/$name" || fail "$f: cannot copy it to the tablet"
        fi
        rel="$OUTBOX/$name"
    fi
    # The tablet keeps names in NFC (the mount's nfc option), macOS often hands them over in NFD.
    printf '%s\n' "$rel" | iconv -f UTF-8-MAC -t UTF-8 >> "$list" || fail "$rel: not UTF-8"
done
answer=$(curl -sS --max-time 30 -H 'Content-Type: text/plain' --data-binary @"$list" "$URL" 2>&1) ||
    fail "the DarwinDroid app did not answer at $URL ($answer)"
case $answer in
    error*) fail "${answer#error: }" ;;
    *) say "Quick Share" "$answer" ;;
esac
