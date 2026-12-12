#!/usr/bin/env python3
# SPDX-FileCopyrightText: 2026 DarwinDroid contributors
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Install the guest's camera (build-guest.sh, avf/docs/reports/camera.md) on the Data volume of the AVF macOS disk, in place, the
way avf/clip/stage-guest.py stages the clipboard. Run on the WSL host as the build user (sudo: losetup, mount with
WS/sources/linux-apfs-rw/apfs.ko), with the VM stopped:

    stage-guest.py [--port PORT] [--run-at-load] GUEST_DIR IMAGE
    stage-guest.py --remove IMAGE

GUEST_DIR is build-guest.sh's OUT/guest. IMAGE is a macos.img (or the redeploy's macos-stage.img) with its disk.json beside it.

    DarwinDroidCamera.systemextension -> /Library/Application Support/DarwinDroid/DarwinDroidCamera.systemextension
    ddcam-ctl                -> /usr/local/bin/ddcam-ctl
    a LaunchDaemon            -> /Library/LaunchDaemons/dev.darwindroid.camera.plist  (log /tmp/ddcam.log)

The job is how the extension registers without the system extension daemon. It has the three things the system's own camera
extensions' jobs have: the Mach service the bundle's Info.plist names, the role account _cmiodalassistants, and a launch event on
CoreMediaIO's stream com.apple.cmio.registerassistantservice.system-extensions.matching that names the bundle identifier. CoreMediaIO
fires that event when it looks for cameras, launchd starts the job, and the extension answers with its endpoint. The job is not
kept alive and does not run at load, as theirs do not: it starts when the first Mac app asks for cameras, and the app's connection
(every 2 s) finds it then. --run-at-load starts it at boot instead, for the experiment in the report.

Everything root-owned: the executables 755, the rest 644. The log is in /tmp because the role account cannot write to /var/log; it
holds sizes and counts only. PORT (default 5420) must match the app's. --remove takes everything out again. Both CDHashes must be in
the boot's trust cache too (make-avf-boot.py --gpu-bundle GUEST_DIR).
"""
import argparse
import json
import os
import plistlib
import subprocess
import tempfile
from pathlib import Path

IDENTIFIER = 'dev.darwindroid.camera'     # bundle-plist.py's
BUNDLE = 'Library/Application Support/DarwinDroid/DarwinDroidCamera.systemextension'
EXECUTABLE = 'Contents/MacOS/DarwinDroidCamera'
CTL = 'usr/local/bin/ddcam-ctl'
JOB = f'Library/LaunchDaemons/{IDENTIFIER}.plist'
LOG = '/tmp/ddcam.log'
EVENTS = 'com.apple.cmio.registerassistantservice.system-extensions.matching'
MACHO = (b'\xcf\xfa\xed\xfe', b'\xca\xfe\xba\xbe')


def sudo(*command):
    subprocess.run(['sudo', *map(str, command)], check=True)


def install(source, target, mode):
    sudo('mkdir', '-p', target.parent)
    sudo('cp', source, target)
    sudo('chown', '0:0', target)
    sudo('chmod', mode, target)


def job(port, run_at_load):
    """The LaunchDaemon's plist, as bytes."""
    entries = {
        'Label': IDENTIFIER,
        'ProgramArguments': [f'/{BUNDLE}/{EXECUTABLE}', '-p', str(port)],
        'UserName': '_cmiodalassistants',
        'GroupName': '_cmiodalassistants',
        'MachServices': {IDENTIFIER: True},
        'LaunchEvents': {EVENTS: {IDENTIFIER: {'CMIOExtensionBundleIdentifier': IDENTIFIER}}},
        'POSIXSpawnType': 'Interactive',
        'StandardOutPath': LOG,
        'StandardErrorPath': LOG,
    }
    if run_at_load:
        entries['RunAtLoad'] = True
    return plistlib.dumps(entries, fmt=plistlib.FMT_XML)


def main():
    parser = argparse.ArgumentParser(usage='%(prog)s [--port PORT] [--run-at-load] GUEST_DIR IMAGE | --remove IMAGE',
                                     description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument('--port', type=int, default=5420)
    parser.add_argument('--run-at-load', action='store_true')
    parser.add_argument('--remove', action='store_true')
    parser.add_argument('--print-job', action='store_true', help=argparse.SUPPRESS)   # the plist to stdout, nothing else (tests)
    parser.add_argument('paths', nargs='*', help=argparse.SUPPRESS)
    args = parser.parse_args()
    if not 1024 <= args.port <= 65535:
        parser.error('the port must be 1024..65535 (virtmgr refuses lower vsock ports)')
    if args.print_job:
        os.write(1, job(args.port, args.run_at_load))
        return
    if args.remove != (len(args.paths) == 1) or not 1 <= len(args.paths) <= 2:
        parser.error('give GUEST_DIR IMAGE, or --remove IMAGE')
    image = Path(args.paths[-1]).resolve()
    guest = None if args.remove else Path(args.paths[0]).resolve()
    if guest:
        bundle = guest / 'DarwinDroidCamera.systemextension'
        for f in (bundle / 'Contents/Info.plist', bundle / EXECUTABLE, guest / 'ddcam-ctl'):
            if not f.is_file():
                raise SystemExit(f'{f}: missing (run build-guest.sh)')
            if f.suffix != '.plist' and f.read_bytes()[:4] not in MACHO:
                raise SystemExit(f'{f}: not a Mach-O file')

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
                sudo('rm', '-rf', root / BUNDLE, root / CTL, root / JOB)
                if args.remove:
                    print(f'removed /{BUNDLE}, /{CTL}, /{JOB}')
                    return
                target = root / BUNDLE
                sudo('mkdir', '-p', target.parent)
                sudo('cp', '-r', guest / 'DarwinDroidCamera.systemextension', target)
                sudo('chown', '-R', '0:0', target.parent)
                sudo('chmod', '-R', 'u=rwX,go=rX', target.parent)
                sudo('chmod', '755', target / EXECUTABLE)
                install(guest / 'ddcam-ctl', root / CTL, '755')
                with tempfile.NamedTemporaryFile('wb', suffix='.plist', dir=str(image.parent), delete=False) as f:
                    f.write(job(args.port, args.run_at_load))
                try:
                    install(f.name, root / JOB, '644')
                finally:
                    os.unlink(f.name)
                print(f'DarwinDroidCamera: /{BUNDLE}, LaunchDaemon /{JOB} (port {args.port}, log {LOG}'
                      f'{", runs at load" if args.run_at_load else ""}); ddcam-ctl: /{CTL}')
            finally:
                sudo('umount', scratch)
    finally:
        sudo('losetup', '-d', loop)


if __name__ == '__main__':
    main()
