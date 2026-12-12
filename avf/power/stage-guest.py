#!/usr/bin/env python3
# SPDX-FileCopyrightText: 2026 DarwinDroid contributors
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Install the guest's battery daemon (build-guest.sh, avf/docs/reports/battery.md) on the Data volume of the AVF macOS disk, in place,
the way avf/net/guest/stage-ddnetd.py stages the network. Run on the WSL host as the build user (sudo: losetup, mount with
WS/sources/linux-apfs-rw/apfs.ko), with the VM stopped:

    stage-guest.py [--port PORT] [--display on|off] [--lowpower on|off] DDPOWERD IMAGE
    stage-guest.py --remove IMAGE

    ddpowerd      -> /usr/local/libexec/ddpowerd
    a LaunchDaemon -> /Library/LaunchDaemons/dev.darwindroid.ddpowerd.plist  (ddpowerd -p PORT as root, kept alive, log /var/log/ddpowerd.log)
    --display      -> /var/db/ddpowerd.display   on: the Mac's display sleeps while the tablet's screen is off
    --lowpower     -> /var/db/ddpowerd.lowpower  off: Low Power Mode no longer follows Android's Battery Saver

A switch not given keeps what the image has (ddpowerd reads them at every change; without the files the display stays awake and Low
Power Mode follows Battery Saver). PORT (default 5400) must match the app's "power" extra. The binary's CDHash must be in the boot's
trust cache too (make-avf-boot.py --gpu-bundle OUT/guest). --remove takes the binary, the job and the switches out again.
"""
import argparse
import json
import os
import plistlib
import subprocess
import tempfile
from pathlib import Path

BINARY = 'usr/local/libexec/ddpowerd'
JOB = 'Library/LaunchDaemons/dev.darwindroid.ddpowerd.plist'
LOG = '/var/log/ddpowerd.log'
SWITCHES = {'display': 'private/var/db/ddpowerd.display', 'lowpower': 'private/var/db/ddpowerd.lowpower'}
MACHO = (b'\xcf\xfa\xed\xfe', b'\xca\xfe\xba\xbe')


def sudo(*command):
    subprocess.run(['sudo', *map(str, command)], check=True)


def install_bytes(data, target, mode, scratch_dir):
    with tempfile.NamedTemporaryFile('wb', dir=scratch_dir, delete=False) as f:
        f.write(data)
    try:
        sudo('mkdir', '-p', target.parent)
        sudo('cp', f.name, target)
        sudo('chown', '0:0', target)
        sudo('chmod', mode, target)
    finally:
        os.unlink(f.name)


def main():
    parser = argparse.ArgumentParser(usage='%(prog)s [--port PORT] [--display on|off] [--lowpower on|off] DDPOWERD IMAGE | '
                                           '--remove IMAGE', description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument('--port', type=int, default=5400)
    parser.add_argument('--display', choices=('on', 'off'))
    parser.add_argument('--lowpower', choices=('on', 'off'))
    parser.add_argument('--remove', action='store_true')
    parser.add_argument('paths', nargs='+', help=argparse.SUPPRESS)
    args = parser.parse_args()
    if args.remove != (len(args.paths) == 1) or len(args.paths) > 2:
        parser.error('give DDPOWERD IMAGE, or --remove IMAGE')
    if not 1024 <= args.port <= 65535:
        parser.error('the port must be 1024..65535 (virtmgr refuses lower vsock ports)')
    image = Path(args.paths[-1]).resolve()
    binary = None if args.remove else Path(args.paths[0]).resolve()
    if binary and binary.read_bytes()[:4] not in MACHO:
        raise SystemExit(f'{binary}: not a Mach-O file (run build-guest.sh)')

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
                sudo('rm', '-f', root / BINARY, root / JOB)
                if args.remove:
                    sudo('rm', '-f', *(root / p for p in SWITCHES.values()))
                    print(f'removed /{BINARY}, /{JOB} and the switches')
                    return
                install_bytes(binary.read_bytes(), root / BINARY, '755', str(image.parent))
                install_bytes(plistlib.dumps({
                    'Label': 'dev.darwindroid.ddpowerd',
                    'ProgramArguments': ['/' + BINARY, '-p', str(args.port)],
                    'RunAtLoad': True,
                    'KeepAlive': True,
                    'ThrottleInterval': 10,
                    'ProcessType': 'Background',   # a record every 30 s at most: let macOS schedule it like the background job it is
                    'StandardOutPath': LOG,
                    'StandardErrorPath': LOG,
                }, fmt=plistlib.FMT_XML), root / JOB, '644', str(image.parent))
                for name in SWITCHES:
                    value = getattr(args, name)
                    if value:
                        install_bytes(f'{value}\n'.encode(), root / SWITCHES[name], '644', str(image.parent))
                print(f'ddpowerd: /{BINARY}, LaunchDaemon /{JOB} (port {args.port}, log {LOG})'
                      + ''.join(f', {n}={getattr(args, n)}' for n in SWITCHES if getattr(args, n)))
            finally:
                sudo('umount', scratch)
    finally:
        sudo('losetup', '-d', loop)


if __name__ == '__main__':
    main()
