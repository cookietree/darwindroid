#!/usr/bin/env python3
# SPDX-FileCopyrightText: 2026 DarwinDroid contributors
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""The macOS disk of the Android AVF VM: macOS-DroidVM's new install (scripts/make-macos-disk.py: the IPSW's System volume with the
SystemOS cryptex merged in, a new Data volume in its group, Preboot, VM, Update, Hardware and xART) in one APFS container, built in
its final place, an Apple_APFS_ISC partition at 1 MiB of a GPT disk. That is macOS-DroidVM's data-pcie.img (MACOS_DATA_PCI=1,
docs/k27-vmapple-pcie-msi-plan.md P4), made directly instead of converted from a Data store: AVF's crosvm has no virtio-mmio for the
store, and AVFVirtioBlock (avf/kext) reads and writes the disk itself.

    make-avf-disk.py [--size-gib 48] [--data-uuid UUID] OUTPUT_DIR        (WS=/opt/darwindroid/macOS-DroidVM, MACOS_TAG=27.2)

Inputs: those of make-macos-disk.py in WS/artifacts/TAG (os.raw, dec/*.dmg, app-cryptex/*.dmg: avf/k27/build.sh inputs).
Output in OUTPUT_DIR: macos.img (sparse), disk.json (the volumes' UUIDs; the System volume's is MACOS_ROOT_UUID for the ADT).
Needs sudo (losetup, mount) and WS/sources/linux-apfs-rw/apfs.ko for the running kernel (avf/disk/build-apfs-ko.sh).

Why ISC: launchd's mount-phase-1 (apfs_boot_util) mounts the xART volume of the iBoot System Container and aborts without it; it
takes for that container the APFS volume of role xART whose nearest plain IOMedia has the Content Hint of an ISC partition, and
IOGUIDPartitionScheme gives the partition's IOMedia its type GUID as Content Hint (docs/k27-real-disk-layout-plan.md P5).
"""
import argparse
import importlib.util
import json
import os
import struct
import subprocess
import tempfile
import uuid
import zlib
from pathlib import Path

MIB = 1 << 20
SECTOR = 512
APPLE_APFS_ISC = '69646961-6700-11AA-AA11-00306543ECAC'
ENTRIES, ENTRY_SIZE = 128, 128


def load_make_macos_disk(ws):
    spec = importlib.util.spec_from_file_location('make_macos_disk', ws / 'scripts/make-macos-disk.py')
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


def gpt(total_sectors, first, last, name):
    """Protective MBR + primary GPT (the first MiB) and backup GPT (the last MiB) for one partition FIRST..LAST (sectors)."""
    entries = bytearray(ENTRIES * ENTRY_SIZE)
    entries[:16] = uuid.UUID(APPLE_APFS_ISC).bytes_le
    entries[16:32] = uuid.uuid4().bytes_le
    struct.pack_into('<QQQ', entries, 32, first, last, 0)
    encoded = name.encode('utf-16le')[:72]
    entries[56:56 + len(encoded)] = encoded
    disk_guid = uuid.uuid4().bytes_le
    table_sectors = len(entries) // SECTOR

    def header(at, other, table):
        data = bytearray(SECTOR)
        struct.pack_into('<8sIIIIQQQQ16sQIII', data, 0, b'EFI PART', 0x10000, 92, 0, 0, at, other, 2 + table_sectors,
                         total_sectors - 2 - table_sectors, disk_guid, table, ENTRIES, ENTRY_SIZE, zlib.crc32(entries))
        struct.pack_into('<I', data, 16, zlib.crc32(data[:92]))
        return data

    prefix = bytearray(MIB)
    prefix[446:462] = struct.pack('<B3sB3sII', 0, b'\0\2\0', 0xee, b'\xff' * 3, 1, min(total_sectors - 1, 0xffffffff))
    prefix[510:512] = b'\x55\xaa'
    prefix[SECTOR:2 * SECTOR] = header(1, total_sectors - 1, 2)
    prefix[2 * SECTOR:2 * SECTOR + len(entries)] = entries
    suffix = bytearray(MIB)
    suffix[-SECTOR - len(entries):-SECTOR] = entries
    suffix[-SECTOR:] = header(total_sectors - 1, 1, total_sectors - 1 - table_sectors)
    return bytes(prefix), bytes(suffix)


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument('--size-gib', type=int, default=48, help='the APFS container (the disk is 2 MiB larger)')
    parser.add_argument('--data-uuid', default=None)
    parser.add_argument('output', type=Path)
    args = parser.parse_args()
    ws = Path(os.environ.get('WS', '/opt/darwindroid/macOS-DroidVM')).resolve()
    disk = load_make_macos_disk(ws)
    volumes = disk.volumes

    logical = args.size_gib << 30
    total = logical + 2 * MIB
    data_uuid = (args.data_uuid or str(uuid.uuid4())).upper()
    output = args.output.resolve()
    output.mkdir(parents=True, exist_ok=True)
    image = output / 'macos.img'
    with open(image, 'xb') as handle:
        handle.truncate(total)
    roles = disk.build_container(image, MIB, logical, data_uuid)
    print('volumes', {volumes.ROLE_NAMES.get(r, hex(r)): v for r, v in roles.items()})

    if subprocess.run(['grep', '-q', '^apfs ', '/proc/modules']).returncode:
        disk.sudo('insmod', disk.APFS_KO)
    loop = subprocess.check_output(['sudo', 'losetup', '--find', '--show', '--offset', str(MIB), '--sizelimit', str(logical),
                                    str(image)], text=True).strip()
    try:
        with tempfile.TemporaryDirectory(prefix='macos-disk-', dir=str(output)) as scratch:
            disk.fill(loop, roles, Path(scratch))
    finally:
        disk.sudo('losetup', '-d', loop)

    prefix, suffix = gpt(total // SECTOR, MIB // SECTOR, (MIB + logical) // SECTOR - 1, 'AVF macOS')
    with open(image, 'r+b') as handle:
        handle.write(prefix)
        handle.seek(total - MIB)
        handle.write(suffix)

    names = {'S': 'system', 'D': 'data', **{role: name.lower() for name, role in disk.OTHER_VOLUMES}}
    layout = {'tag': disk.TAG, 'image': image.name, 'bytes': total, 'partition': {'type': APPLE_APFS_ISC, 'offset': MIB, 'bytes': logical},
              **{names[volumes.ROLE_NAMES[r]]: {'index': i, 'uuid': u} for r, (i, u) in roles.items()}}
    (output / 'disk.json').write_text(json.dumps(layout, indent=2) + '\n')
    used = os.stat(image).st_blocks * 512
    print(f'{image}: {total >> 30} GiB, {used >> 20} MiB allocated')
    print(f'MACOS_ROOT_UUID={roles[volumes.ROLES["S"]][1]}')


if __name__ == '__main__':
    main()
