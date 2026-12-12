#!/usr/bin/env python3
# SPDX-FileCopyrightText: 2026 DarwinDroid contributors
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Copy guest files of the remote GPU to the Data volume of the AVF macOS disk, in place: binaries (build-guest.sh: avf-gpu-probe;
metal/build-metal.sh: avf-metal-probe, avf-ca-census) to /usr/local/bin, bundles (metal/build-metal.sh: AVFRemoteMetal.bundle) to
/Library/GPUBundles. Run on the WSL host as the build user (sudo: losetup, mount with WS/sources/linux-apfs-rw/apfs.ko), with the VM
stopped:

    stage-guest.py FILE [FILE ...] IMAGE

IMAGE is a macos.img (or the redeploy's macos-stage.img) with its disk.json beside it. /usr/local is a firmlink into the Data volume,
so a binary lands at usr/local/bin there, root-owned, mode 755. A bundle (a directory with Contents/Info.plist) replaces
Library/GPUBundles/NAME.bundle as avf/disk/stage-avf-disk.py --gpu-bundle stages one: root-owned, its executables 755, the rest 644.
Every Mach-O's CDHash must be in the boot's trust cache too (make-avf-boot.py --gpu-bundle DIR).
"""
import json
import os
import subprocess
import sys
import tempfile
from pathlib import Path


def sudo(*command):
    subprocess.run(['sudo', *map(str, command)], check=True)


def main():
    if len(sys.argv) < 3:
        raise SystemExit(__doc__)
    files, image = [Path(p).resolve() for p in sys.argv[1:-1]], Path(sys.argv[-1]).resolve()
    bundles = [f for f in files if f.is_dir()]
    binaries = [f for f in files if not f.is_dir()]
    for bundle in bundles:
        if not (bundle / 'Contents/Info.plist').is_file():
            raise SystemExit(f'{bundle}: not a bundle (Contents/Info.plist)')
    for binary in binaries:
        if binary.read_bytes()[:4] not in (b'\xcf\xfa\xed\xfe', b'\xca\xfe\xba\xbe'):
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
            sudo('mount', '-t', 'apfs', '-o', f'readwrite,vol={layout["data"]["index"]}', loop, scratch)
            try:
                for binary in binaries:
                    target = Path(scratch) / 'usr/local/bin' / binary.name
                    sudo('mkdir', '-p', target.parent)
                    sudo('cp', binary, target)
                    sudo('chown', '0:0', target)
                    sudo('chmod', '755', target)
                    print(f'{binary.name}: /usr/local/bin/{binary.name}')
                for bundle in bundles:
                    target = Path(scratch) / 'Library/GPUBundles' / bundle.name
                    sudo('rm', '-rf', target)
                    sudo('mkdir', '-p', target.parent)
                    sudo('cp', '-r', bundle, target)
                    sudo('chown', '-R', '0:0', target)
                    sudo('chmod', '-R', 'u=rwX,go=rX', target)
                    executables = [target / f.relative_to(bundle) for f in bundle.rglob('*') if f.is_file() and os.access(f, os.X_OK)]
                    if executables:
                        sudo('chmod', '755', *executables)
                    print(f'{bundle.name}: /Library/GPUBundles/{bundle.name}')
            finally:
                sudo('umount', scratch)
    finally:
        sudo('losetup', '-d', loop)


if __name__ == '__main__':
    main()
