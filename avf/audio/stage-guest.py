#!/usr/bin/env python3
# SPDX-FileCopyrightText: 2026 DarwinDroid contributors
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Copy the guest's sound (build-guest.sh, avf/docs/reports/audio-bluetooth.md) to the Data volume of the AVF macOS disk, in place, the
way avf/gpu/remote/stage-guest.py stages the GPU probe. Run on the WSL host as the build user (sudo: losetup, mount with
WS/sources/linux-apfs-rw/apfs.ko), with the VM stopped:

    stage-guest.py [--port PORT] [--no-relay] GUEST_DIR IMAGE
    stage-guest.py --remove IMAGE

GUEST_DIR is build-guest.sh's OUT/guest. IMAGE is a macos.img (or the redeploy's macos-stage.img) with its disk.json beside it.

    DarwinDroidAudio.driver   -> /Library/Audio/Plug-Ins/HAL/DarwinDroidAudio.driver   (coreaudiod loads it when it starts)
    ddaudio-relay    -> /usr/local/libexec/ddaudio-relay
    ddaudio-ctl      -> /usr/local/bin/ddaudio-ctl                    (/usr/local/bin is on the console shell's PATH)
    a LaunchDaemon    -> /Library/LaunchDaemons/dev.darwindroid.audio-relay.plist   (ddaudio-relay -p PORT, as nobody, kept alive)

Everything root-owned: directories and executables 755, the rest 644. /usr/local is a firmlink into the Data volume. The relay waits
on 127.0.0.1:PORT and touches vsock only while the plug-in uses it (when the driver host's sandbox refuses AF_VSOCK), so it costs
nothing when the plug-in reaches the app itself; --no-relay leaves it out. PORT (default 5200) must match build-guest.sh's PORT.
--remove takes all four out again. Every Mach-O's CDHash must be in the boot's trust cache too (make-avf-boot.py --gpu-bundle GUEST_DIR).
"""
import argparse
import json
import os
import plistlib
import subprocess
import tempfile
from pathlib import Path

DRIVER = 'Library/Audio/Plug-Ins/HAL/DarwinDroidAudio.driver'
RELAY = 'usr/local/libexec/ddaudio-relay'
CTL = 'usr/local/bin/ddaudio-ctl'
JOB = 'Library/LaunchDaemons/dev.darwindroid.audio-relay.plist'
MACHO = (b'\xcf\xfa\xed\xfe', b'\xca\xfe\xba\xbe')


def sudo(*command):
    subprocess.run(['sudo', *map(str, command)], check=True)


def install(source, target, mode):
    sudo('mkdir', '-p', target.parent)
    sudo('cp', source, target)
    sudo('chown', '0:0', target)
    sudo('chmod', mode, target)


def main():
    parser = argparse.ArgumentParser(usage='%(prog)s [--port PORT] [--no-relay] GUEST_DIR IMAGE | --remove IMAGE',
                                     description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument('--port', type=int, default=5200)
    parser.add_argument('--no-relay', action='store_true')
    parser.add_argument('--remove', action='store_true')
    parser.add_argument('paths', nargs='+', help=argparse.SUPPRESS)
    args = parser.parse_args()
    if args.remove != (len(args.paths) == 1) or len(args.paths) > 2:
        parser.error('give GUEST_DIR IMAGE, or --remove IMAGE')
    if not 1024 <= args.port <= 65535:
        parser.error('the port must be 1024..65535 (virtmgr refuses lower vsock ports)')
    image = Path(args.paths[-1]).resolve()
    guest = None if args.remove else Path(args.paths[0]).resolve()
    if guest:
        driver = guest / 'DarwinDroidAudio.driver'
        needed = [driver / 'Contents/Info.plist', driver / 'Contents/MacOS/DarwinDroidAudio', guest / 'ddaudio-ctl']
        if not args.no_relay:
            needed.append(guest / 'ddaudio-relay')
        for f in needed:
            if not f.is_file():
                raise SystemExit(f'{f}: missing (run build-guest.sh)')
            if f.suffix != '.plist' and f.read_bytes()[:4] not in MACHO:
                raise SystemExit(f'{f}: not a Mach-O file')
        plist_port = plistlib.loads((driver / 'Contents/Info.plist').read_bytes()).get('DarwinDroidAudioPort')
        if plist_port != args.port:
            raise SystemExit(f'the driver was built for port {plist_port}, not {args.port}: PORT={args.port} build-guest.sh')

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
                sudo('rm', '-rf', root / DRIVER, root / RELAY, root / CTL, root / JOB)
                if args.remove:
                    print(f'removed /{DRIVER}, /{RELAY}, /{CTL}, /{JOB}')
                    return
                target = root / DRIVER
                sudo('mkdir', '-p', target.parent)
                sudo('cp', '-r', guest / 'DarwinDroidAudio.driver', target)
                sudo('chown', '-R', '0:0', target)
                sudo('chmod', '-R', 'u=rwX,go=rX', target)
                sudo('chmod', '755', target / 'Contents/MacOS/DarwinDroidAudio')
                print(f'DarwinDroidAudio.driver: /{DRIVER} (port {args.port})')
                install(guest / 'ddaudio-ctl', root / CTL, '755')
                print(f'ddaudio-ctl: /{CTL}')
                if args.no_relay:
                    return
                install(guest / 'ddaudio-relay', root / RELAY, '755')
                job = plistlib.dumps({
                    'Label': 'dev.darwindroid.audio-relay',
                    'ProgramArguments': ['/' + RELAY, '-p', str(args.port)],
                    'UserName': 'nobody',
                    'RunAtLoad': True,
                    'KeepAlive': True,
                    'ThrottleInterval': 5,
                    'ProcessType': 'Interactive',
                }, fmt=plistlib.FMT_XML)
                with tempfile.NamedTemporaryFile('wb', suffix='.plist', dir=str(image.parent), delete=False) as f:
                    f.write(job)
                try:
                    install(f.name, root / JOB, '644')
                finally:
                    os.unlink(f.name)
                print(f'ddaudio-relay: /{RELAY}, LaunchDaemon /{JOB}')
            finally:
                sudo('umount', scratch)
    finally:
        sudo('losetup', '-d', loop)


if __name__ == '__main__':
    main()
