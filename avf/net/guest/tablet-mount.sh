#!/bin/sh
# SPDX-FileCopyrightText: 2026 DarwinDroid contributors
# SPDX-License-Identifier: BSD-2-Clause-Patent
# The tablet's storage at /Volumes/Tablet (avf/docs/reports/tablet-files.md): the DarwinDroid app serves it over NFSv3 at the gateway's
# port 2049 (avf/net/app/ddfs.c, through the NAT); this mounts it once the server answers and checks again every 10 seconds, so the
# folder comes back after the app's network restarts. Run by the LaunchDaemon dev.darwindroid.tablet-mount as root (stage-ddnetd.py
# installs it as /usr/local/libexec/darwindroid-tablet-mount, log /var/log/darwindroid-tablet-mount.log). Finder shows the volume under
# Locations (Finder > Settings > Sidebar > Connected servers) and ejecting it is fine: the next check mounts it again.
#
# The app refuses the mount until it has All files access (Settings on the tablet, or the app's Files button): the log then says
# "Permission denied" and this asks again every 30 seconds.
HOST=${TABLET_HOST:-10.0.2.2}
MNT=${TABLET_MNT:-/Volumes/Tablet}
# nfc: names go to the tablet in NFC (Android's form); soft,intr: calls fail instead of hanging when the app is gone; locallocks:
# no lock daemon; noresvport: no privileged source port (the NAT does not need one); acdirmin/acdirmax: files that arrive on the
# tablet (Quick Share, the camera) show in Finder within seconds, not a minute.
OPTS=vers=3,tcp,port=2049,mountport=2049,noresvport,locallocks,nfc,soft,intr,timeo=50,retrans=6,rsize=131072,wsize=131072,rdirplus,acdirmin=1,acdirmax=5
export PATH=/usr/bin:/bin:/usr/sbin:/sbin

log() { echo "$(date '+%Y-%m-%d %H:%M:%S') $*"; }
mounted() { mount | grep -q " on $MNT (nfs"; }

last=
while :; do
    wait=10
    if mounted; then
        state="mounted at $MNT"
    elif nc -z -G 2 "$HOST" 2049 >/dev/null 2>&1; then
        mkdir -p "$MNT"
        if out=$(mount_nfs -o "$OPTS" "$HOST:/" "$MNT" 2>&1); then
            state="mounted at $MNT"
        else
            state="the app refused the mount or it failed: $out"
            rmdir "$MNT" 2>/dev/null
            wait=30
        fi
    else
        state="no file server at $HOST:2049 yet (the app's network starts with the VM's ddnetd)"
    fi
    [ "$state" != "$last" ] && log "$state"
    last=$state
    sleep $wait
done
