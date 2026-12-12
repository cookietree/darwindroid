#!/usr/bin/env python3
# SPDX-FileCopyrightText: 2026 DarwinDroid contributors
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Install the guest's end of the shared clipboard (build-guest.sh, avf/docs/reports/clipboard.md) on the Data volume of the AVF macOS
disk, in place, the way avf/audio/stage-guest.py stages the sound. Run on the WSL host as the build user (sudo: losetup, mount with
WS/sources/linux-apfs-rw/apfs.ko), with the VM stopped:

    stage-guest.py [--port PORT] GUEST_DIR IMAGE
    stage-guest.py --remove IMAGE

GUEST_DIR is build-guest.sh's OUT/guest. IMAGE is a macos.img (or the redeploy's macos-stage.img) with its disk.json beside it.

    ddclipd        -> /usr/local/libexec/ddclipd
    a LaunchDaemon  -> /Library/LaunchDaemons/dev.darwindroid.ddclipd.plist  (ddclipd -s -p PORT as root, kept alive, log
                       /tmp/ddclipd.log)

The pasteboard belongs to the login session, so the copy that touches it must run there as the user: the daemon (ddclipd -s) starts
ddclipd -u UID in the session of the user at the console with launchctl asuser, and stops it at logout. It was a LaunchAgent in
/Library/LaunchAgents before, and macOS showed "ddclipd can run in the background" for it at every login; a daemon's notice comes
once. Staging removes that agent's plist. The log holds formats and lengths only, never what was copied. Everything root-owned: the
executable 755, the plist 644. /usr/local is a firmlink into the Data volume. PORT (default 5410) must match the app's "clip" extra.
--remove takes everything out again. The binary's CDHash must be in the boot's trust cache too (make-avf-boot.py --gpu-bundle
GUEST_DIR).
"""
import argparse
import json
import os
import plistlib
import subprocess
import tempfile
from pathlib import Path

BINARY = 'usr/local/libexec/ddclipd'
JOB = 'Library/LaunchDaemons/dev.darwindroid.ddclipd.plist'
OLD_AGENT = 'Library/LaunchAgents/dev.darwindroid.ddclipd.plist'   # how it was installed until 2026-12-10
LOG = '/tmp/ddclipd.log'
MACHO = (b'\xcf\xfa\xed\xfe', b'\xca\xfe\xba\xbe')


def sudo(*command):
    subprocess.run(['sudo', *map(str, command)], check=True)


def install(source, target, mode):
    sudo('mkdir', '-p', target.parent)
    sudo('cp', source, target)
    sudo('chown', '0:0', target)
    sudo('chmod', mode, target)


def job(port):
    """The LaunchDaemon's plist, as bytes."""
    return plistlib.dumps({
        'Label': 'dev.darwindroid.ddclipd',
        'ProgramArguments': ['/' + BINARY, '-s', '-p', str(port)],
        'RunAtLoad': True,
        'KeepAlive': True,
        'ThrottleInterval': 5,
        'StandardOutPath': LOG,
        'StandardErrorPath': LOG,
    }, fmt=plistlib.FMT_XML)


def main():
    parser = argparse.ArgumentParser(usage='%(prog)s [--port PORT] GUEST_DIR IMAGE | --remove IMAGE',
                                     description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument('--port', type=int, default=5410)
    parser.add_argument('--remove', action='store_true')
    parser.add_argument('--print-job', action='store_true', help=argparse.SUPPRESS)   # the plist to stdout, nothing else (tests)
    parser.add_argument('paths', nargs='*', help=argparse.SUPPRESS)
    args = parser.parse_args()
    if not 1024 <= args.port <= 65535:
        parser.error('the port must be 1024..65535 (virtmgr refuses lower vsock ports)')
    if args.print_job:
        os.write(1, job(args.port))
        return
    if args.remove != (len(args.paths) == 1) or not 1 <= len(args.paths) <= 2:
        parser.error('give GUEST_DIR IMAGE, or --remove IMAGE')
    image = Path(args.paths[-1]).resolve()
    guest = None if args.remove else Path(args.paths[0]).resolve()
    if guest:
        binary = guest / 'ddclipd'
        if not binary.is_file():
            raise SystemExit(f'{binary}: missing (run build-guest.sh)')
        if binary.read_bytes()[:4] not in MACHO:
            raise SystemExit(f'{binary}: not a Mach-O file')

    ws = Path(os.environ.get('WS', '/opt/darwindroid/macOS-DroidVM'))
    layout = json.loads((image.parent / 'disk.json').read_text())
    partition = layout['partition']
    if subprocess.run(['grep', '-q', '^apfs ', '/proc/modules']).returncode:
        sudo('insmod', ws / 'sources/linux-apfs-rw/apfs.ko')
    loop = subprocess.check_output(['sudo', 'losetup', '--find', '--show', '--offset', str(partition['offset']), '--sizelimit',
                                    str(partition['bytes']), str(image)], text=True).strip()
    try:
        with tempfile.TemporaryDirectory(prefix='stage-', dir=str(image.parent)) as scratch:
            root = Path(scratch)
            sudo('mount', '-t', 'apfs', '-o', f'readwrite,vol={layout["data"]["index"]}', loop, scratch)
            try:
                sudo('rm', '-f', root / BINARY, root / JOB, root / OLD_AGENT)
                if args.remove:
                    print(f'removed /{BINARY}, /{JOB}, /{OLD_AGENT}')
                    return
                install(guest / 'ddclipd', root / BINARY, '755')
                with tempfile.NamedTemporaryFile('wb', suffix='.plist', dir=str(image.parent), delete=False) as f:
                    f.write(job(args.port))
                try:
                    install(f.name, root / JOB, '644')
                finally:
                    os.unlink(f.name)
                print(f'ddclipd: /{BINARY}, LaunchDaemon /{JOB} (port {args.port}, log {LOG})')
            finally:
                sudo('umount', scratch)
    finally:
        sudo('losetup', '-d', loop)


if __name__ == '__main__':
    main()
