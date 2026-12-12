#!/bin/sh
# SPDX-FileCopyrightText: 2026 DarwinDroid contributors
# SPDX-License-Identifier: BSD-2-Clause-Patent
# ddnet-test: times the guest's network from the console (avf/docs/reports/network-bridge.md). stage-ddnetd.py installs it as
# /usr/local/bin/ddnet-test. Run it as root (the statistics need a signal to ddnetd).
#
#   ddnet-test [all|local|net|stats|files] [COUNT]        (default: all 20)
#
#   local  the link alone, against the app's test service on 10.0.2.2:8080 (the NAT, the vsock and this guest; no internet):
#          20 MB down in one stream and in four, 20 MB up, COUNT short fetches
#   net    the internet through the tablet: COUNT short HTTPS fetches (a line each: DNS, TCP, TLS, first byte, total, all in
#          seconds from the start), 20 MB down and 20 MB up (speed.cloudflare.com)
#   stats  ddnetd's statistics and the app's (asked with SIGUSR1; they land in /var/log/ddnetd.log, the app's as "app: ..."),
#          with the open connections that brought the most, and AVFVsock's counters
#   files  the tablet's folder (avf/docs/reports/tablet-files.md): the mount, the server's port, the mount job's log, and 64 MiB
#          written to /Volumes/Tablet/Download with dd and read back (the file is removed again); not part of all. Each step says
#          what it does first and is stopped when it takes longer than its limit. TABLET_MNT sets another folder (tests).
#
# Lines that start with "=" are the results; the rest are the single measurements.
MODE=${1:-all}
COUNT=${2:-20}
GW=10.0.2.2:8080
BIG=20000000
MNT=${TABLET_MNT:-/Volumes/Tablet}
TMP=$(mktemp -d /tmp/ddnet-test.XXXXXX) || exit 1
trap 'rm -rf "$TMP"' EXIT

# transfer LABEL CURL-ARGUMENTS...: one transfer; "= LABEL: HTTP code, MB, seconds, MB/s"
transfer() {
    label=$1
    shift
    r=$(curl -sS -o /dev/null --max-time 120 -H 'Expect:' -w '%{http_code} %{size_download} %{size_upload} %{time_total}' "$@" \
        2>"$TMP/err")
    [ -s "$TMP/err" ] && sed "s/^/  $label: /" "$TMP/err"
    echo "$r" | awk -v l="$label" '{
        b = $2 > $3 ? $2 : $3
        printf "= %s: HTTP %s, %.1f MB in %.2f s = %.1f MB/s\n", l, $1, b / 1e6, $4, ($4 > 0 ? b / 1e6 / $4 : 0) }'
}

# streams LABEL N: N downloads of BIG/N bytes each from the test service at once; the sum over the slowest one's time
streams() {
    n=$2
    : > "$TMP/streams"
    i=0
    while [ $i -lt "$n" ]; do
        curl -sS -o /dev/null --max-time 120 -w '%{http_code} %{size_download} %{time_total}\n' "http://$GW/down?bytes=$((BIG / n))" \
            >> "$TMP/streams" 2>>"$TMP/err" &
        i=$((i + 1))
    done
    wait
    awk -v l="$1" '{ b += $2; if ($3 > t) t = $3; if ($1 != 200) bad++ }
        END { printf "= %s: %.1f MB in %.2f s = %.1f MB/s%s\n", l, b / 1e6, t, (t > 0 ? b / 1e6 / t : 0),
              bad ? sprintf(" (%d streams failed)", bad) : "" }' "$TMP/streams"
}

# fetches LABEL COUNT URL...: COUNT fetches, going round the URLs; a line each, then the totals' minimum, median and maximum
fetches() {
    label=$1
    n=$2
    shift 2
    : > "$TMP/fetches"
    i=0
    while [ $i -lt "$n" ]; do
        for url in "$@"; do
            [ $i -lt "$n" ] || break
            i=$((i + 1))
            r=$(curl -sS -o /dev/null --max-time 20 \
                -w '%{http_code} %{time_namelookup} %{time_connect} %{time_appconnect} %{time_starttransfer} %{time_total} %{size_download}' \
                "$url" 2>"$TMP/err")
            [ -s "$TMP/err" ] && sed "s/^/  $i: /" "$TMP/err"
            echo "$r" >> "$TMP/fetches"
            echo "$r" | awk -v u="$url" -v k=$i '{
                printf "  %2d HTTP %s  dns %.3f  tcp %.3f  tls %.3f  first %.3f  total %.3f  %5d B  %s\n", k, $1, $2, $3, $4, $5, $6, $7, u }'
        done
    done
    sort -n -k6 "$TMP/fetches" | awk -v l="$label" '{ t[NR] = $6; if ($1 != 200 && $1 != 204) bad++ }
        END { printf "= %s: %d fetches, total %.3f / %.3f / %.3f s (min / median / max), %d not 200 or 204\n",
              l, NR, t[1], t[int((NR + 1) / 2)], t[NR], bad }'
}

# bounded SECONDS LABEL COMMAND...: runs COMMAND; if it still runs after SECONDS, says so and stops it (the tablet's folder is
# mounted soft,intr, so a waiting NFS call takes the signal). COMMAND's status, 124 when it was stopped.
bounded() {
    limit=$1 label=$2
    shift 2
    "$@" &
    pid=$!
    n=0
    while kill -0 "$pid" 2>/dev/null; do
        if [ "$n" -ge "$limit" ]; then
            echo "  $label: still running after $limit s, stopped"
            {   # (in braces with stderr closed: no "Terminated" line from the shell)
                pkill -P "$pid"   # /usr/bin/time does not pass the signal on to its command
                kill "$pid"
                sleep 2
                pkill -9 -P "$pid"
                kill -9 "$pid"
                wait "$pid"
            } 2>/dev/null
            return 124
        fi
        sleep 1
        n=$((n + 1))
    done
    wait "$pid"
}

# took FILE BYTES: "S s = R MB/s" from /usr/bin/time -p's "real" in FILE (it includes the close, where the NFS client sends what
# it still holds), or from dd's own line when there is no "real"
took() {
    awk -v n="$2" '/^real / { t = $2 } / bytes transferred in / { d = $5 }
        END { if (t == "") t = d; if (t == "") printf "(no time)"; else printf "%.2f s = %.1f MB/s", t, (t > 0 ? n / 1e6 / t : 0) }' "$1"
}

stats() {
    echo "== statistics"
    if [ -r /var/log/ddnetd.log ]; then
        lines=$(wc -l < /var/log/ddnetd.log)
        if pkill -USR1 -x ddnetd; then
            sleep 2
            tail -n +"$((lines + 1))" /var/log/ddnetd.log | cut -c 1-1200
        else
            echo "  no signal to ddnetd (not running, or not root); its last statistics:"
            grep 'to app' /var/log/ddnetd.log | tail -1
        fi
    fi
    ioreg -r -c AVFVsock -l -w0 | grep -E '"(Statistics|Connections)"' | cut -c 1-1500
}

echo "== ddnet-test $MODE $COUNT, $(date '+%Y-%m-%d %H:%M:%S'), macOS $(sw_vers -productVersion), uid $(id -u)"
route -n get default 2>/dev/null | awk '/gateway|interface/ { printf "  default route %s %s\n", $1, $2 }'

case $MODE in all | local)
    echo "== local: the link alone (the app's test service on $GW)"
    transfer "local down, 1 stream" "http://$GW/down?bytes=$BIG"
    streams "local down, 4 streams" 4
    head -c $BIG /dev/zero > "$TMP/up"
    transfer "local up" --data-binary @"$TMP/up" "http://$GW/up"
    rm -f "$TMP/up"
    fetches "local short fetches" "$COUNT" "http://$GW/"
    ;;
esac

case $MODE in all | net)
    echo "== net: the internet through the tablet"
    fetches "short HTTPS fetches" "$COUNT" https://www.apple.com/library/test/success.html https://www.google.com/generate_204 \
        https://www.cloudflare.com/cdn-cgi/trace https://captive.apple.com/hotspot-detect.html
    transfer "internet down" "https://speed.cloudflare.com/__down?bytes=$BIG"
    head -c $BIG /dev/zero > "$TMP/up"
    transfer "internet up" --data-binary @"$TMP/up" https://speed.cloudflare.com/__up
    rm -f "$TMP/up"
    ;;
esac

case $MODE in files)
    echo "== files: the tablet's folder"
    if mount | grep -q " on $MNT "; then mount | grep " on $MNT " | sed 's/^/  /'
    else echo "  $MNT is not mounted"; fi
    if nc -z -G 2 10.0.2.2 2049 >/dev/null 2>&1; then echo "  10.0.2.2:2049 answers"; else echo "  10.0.2.2:2049 does not answer"; fi
    [ -r /var/log/darwindroid-tablet-mount.log ] && tail -3 /var/log/darwindroid-tablet-mount.log | sed 's/^/  mount job: /'
    if bounded 40 "looking at $MNT/Download" test -d "$MNT/Download"; then
        # A run that was stopped leaves its file behind: its size says how far it got.
        for old in "$MNT"/Download/.ddnet-test-*; do
            [ -e "$old" ] || continue
            echo "  left by an earlier run: $(ls -l "$old" | awk '{ print $5 }') bytes in $old, removed"
            rm -f "$old"
        done
        f=$MNT/Download/.ddnet-test-$$
        size=67108864   # 64 MiB
        echo "  64 MiB of random data to $TMP/src"
        bounded 60 "random data" dd if=/dev/urandom of="$TMP/src" bs=1m count=64 2>"$TMP/dd"
        echo "  writing it to $f"
        if bounded 300 "write" /usr/bin/time -p dd if="$TMP/src" of="$f" bs=1m 2>"$TMP/w"; then
            written=$(took "$TMP/w" $size)
            # Closing a file written over NFS sends what the client still holds and drops its attributes, so the read below asks
            # the tablet again (Apple's NFS client, nfs_vnop_close/open). No purge: it would empty every cache of the whole guest.
            echo "  reading it back"
            if bounded 300 "read" /usr/bin/time -p dd if="$f" of="$TMP/back" bs=1m 2>"$TMP/r"; then
                read_back=$(took "$TMP/r" $size)
                if cmp -s "$TMP/src" "$TMP/back"; then same=same; else same=DIFFERENT; fi
                echo "= files: 64 MiB written in $written, read in $read_back, $same"
            else
                grep -v -e '^real' -e '^user' -e '^sys' "$TMP/r" | sed 's/^/  read: /'
                echo "= files: 64 MiB written in $written, read FAILED"
            fi
        else
            grep -v -e '^real' -e '^user' -e '^sys' "$TMP/w" | sed 's/^/  write: /'
            echo "= files: write FAILED"
        fi
        bounded 60 "removing $f" rm -f "$f"
    else
        echo "  no $MNT/Download"
    fi
    stats
    ;;
esac

case $MODE in all | stats | local | net) stats ;; files) ;; *) echo "usage: ddnet-test [all|local|net|stats|files] [COUNT]" >&2; exit 2 ;; esac
