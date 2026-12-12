#!/system/bin/sh
# SPDX-FileCopyrightText: 2026 DarwinDroid contributors
# SPDX-License-Identifier: BSD-2-Clause-Patent
# macos.sh: boot the macOS VM of xnu-macos.json with this terminal as its serial console, on the tablet. avf/vm/run.sh
# shell puts it in /data/local/tmp/darwindroid beside the VM's files. Run it from an interactive adb shell, with a terminal:
#
#   adb shell -t /data/local/tmp/darwindroid/macos.sh          # from a computer, or from Termux on the tablet itself
#
# The guest's root shell (stage-avf-disk.py --console-shell) comes up about 90 s after the start. Keys go to the guest, Ctrl-C
# included; Ctrl-] stops the VM (run `sync` in the guest first, or `shutdown -h now` with kernel patch 0003). vm run's own messages
# go to vm.log beside this script.
cd "$(dirname "$0")" || exit 1
if [ ! -t 0 ]; then
  echo "macos.sh: needs a terminal (adb shell -t); for piped input use avf/vm/run.sh shell" >&2
  exit 2
fi
tty=$(tty)
saved=$(stty -g)
# Raw keys for the guest; the terminal driver keeps only Ctrl-] as the interrupt key, which ends vm run. -tostop: crosvm (virtmgr's
# child) writes the console straight to the terminal, and must not be stopped for that if it is outside the foreground group.
stty raw -echo -tostop isig intr '^]' quit undef susp undef
trap : INT   # (a handler, not "ignore": vm run gets the signal, this script goes on to restore the terminal)
# Given the terminal as --console-in, crosvm was stopped by SIGTTIN (it read the terminal from outside the foreground process group,
# at least under timeout(1)); cat, in the foreground, hands the keys over through a pipe instead (--console-in needs a file crosvm
# can poll; a pipe is one). The console goes to the terminal by its device path (vm run reuses low descriptors, so /proc/self/fd/N
# would not name it). After the VM ends, cat still waits for a key: it is killed.
# No timeout(1) around vm run: it moves the command into a process group of its own, and Ctrl-] then stopped cat only.
cat | {
  /apex/com.android.virt/bin/vm run --cpu-topology one_cpu --console-in /dev/stdin --console "$tty" xnu-macos.json > vm.log 2>&1
  echo $? > vm.exit
  pkill -P $$ -x cat
}
stty "$saved"
printf '\r\n[macos.sh] VM ended (exit %s); vm run messages: %s/vm.log\r\n' "$(cat vm.exit 2>/dev/null)" "$PWD"
