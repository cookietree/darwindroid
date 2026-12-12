#!/usr/bin/env python3
# SPDX-FileCopyrightText: 2026 DarwinDroid contributors
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""The manifest.json of one system for the app's OS library (avf/docs/bring-your-own-macos.md; the app's side is
avf/app/src/dev/darwindroid/app/OsManifest.java, whose comment shows the file).

    system-manifest.py write --os-verdict OS.json --kernel-verdict KERNEL.json --firmware NAME --boot NAME
                             --disk RAW_IMAGE [--packed NAME] [--boot-disk NAME]... [--id ID] [--name NAME] SYSTEM_DIR
    system-manifest.py check [--supported supported-macos.json] [--allow-testing] [--no-hash] SYSTEM_DIR

write: SYSTEM_DIR holds the firmware and the boot disk under the given names, and the system disk either as RAW_IMAGE itself or
as the gzip NAME of it (--packed; RAW_IMAGE may then lie anywhere: its size, allocated size and SHA-256 are what the manifest
records, because the app checks the file it unpacked). The two verdicts are what `check-ipsw.py --json --role os` and
`--role kernel` printed for the restore images the system was built from (the same file twice when one image fills both roles).

--boot-disk (any number): one more boot disk in SYSTEM_DIR for the same system disk, built for another number of CPUs or another
memory size and named for them, boot-c{CPUS}-m{MIB}.img (the app's settings offer the combinations that have a boot disk:
BootDisks.java). They go into the manifest's boot_disks with their sizes and hashes; a --boot of that form is listed too.

check: what the app checks before and after it copies a system, run here so that a bad folder is found before 20 GB go over a
cable: the manifest's form, its builds against supported-macos.json, each file's presence and size, and (unless --no-hash) each
file's SHA-256, a gzip unpacked on the way. Exit status 0 when the app would take it, 2 when not, 1 when it could not be read.

Standard library only.
"""
import argparse
import gzip
import hashlib
import json
import os
import re
import sys
from datetime import datetime, timezone
from pathlib import Path

HERE = Path(__file__).resolve().parent
PARTS = ('firmware', 'boot', 'disk')
PLAIN_NAME = re.compile(r'[A-Za-z0-9][A-Za-z0-9._-]{0,63}\Z')
DISK_NAME = 'macos.img'   # the name the app's VmRunner opens
BOOT_DISK_NAME = re.compile(r'boot-c([1-9][0-9]?)-m([1-9][0-9]{2,4})\.img\Z')   # BootDisks.NAME


def sha256(path, packed=False):
    """(SHA-256 in hex, bytes) of PATH's contents, of what the gzip PATH unpacks to with packed."""
    digest, size = hashlib.sha256(), 0
    with (gzip.open(path, 'rb') if packed else open(path, 'rb')) as handle:
        while chunk := handle.read(1 << 22):
            digest.update(chunk)
            size += len(chunk)
    return digest.hexdigest(), size


def now():
    return datetime.now(timezone.utc).strftime('%Y-%m-%dT%H:%M:%SZ')


def write(args):
    directory = args.directory
    verdicts = {}
    for role, path in (('os', args.os_verdict), ('kernel', args.kernel_verdict)):
        verdict = json.loads(path.read_text())
        if not verdict.get('ok'):
            raise SystemExit(f'{path}: check-ipsw.py did not accept this image for the role {role}: {"; ".join(verdict.get("reasons", []))}')
        state = verdict.get('roles', {}).get(role, {}).get('state', '')
        if not state.startswith('ok'):
            raise SystemExit(f'{path}: this image does not fill the role {role} ({state or "not checked: run check-ipsw.py --role " + role})')
        verdicts[role] = verdict
    versions = {v['product_version'] for v in verdicts.values()}
    entries = {v['entry'] for v in verdicts.values()}
    if len(versions) != 1 or len(entries) != 1:
        raise SystemExit(f'the two images are of different releases: {sorted(versions)} (entries {sorted(map(str, entries))})')
    version = versions.pop()
    builds = {role: v['build'] for role, v in verdicts.items()}
    files = {}
    for part, name in (('firmware', args.firmware), ('boot', args.boot)):
        digest, size = sha256(directory / name)
        files[part] = {'name': name, 'bytes': size, 'sha256': digest}
    digest, size = sha256(args.disk)
    files['disk'] = {'name': DISK_NAME, 'bytes': size, 'allocated': os.stat(args.disk).st_blocks * 512, 'sha256': digest}
    if args.packed:
        files['disk'].update(packed=args.packed, packed_bytes=(directory / args.packed).stat().st_size)
    elif args.disk.resolve() != (directory / DISK_NAME).resolve():
        raise SystemExit(f'without --packed the system disk must be {directory / DISK_NAME}')
    manifest = {'schema': 1, 'id': args.id or f'macos-{version}-{builds["os"]}', 'name': args.name or f'macOS {version}',
                'product_version': version, 'builds': builds,
                'verdict': {'status': verdicts['os']['status'], 'entry': verdicts['os']['entry'], 'tool': 'check-ipsw.py', 'checked': now()},
                'created': now(), 'files': files}
    boot_disks = []
    for name in dict.fromkeys([args.boot] + args.boot_disk):
        form = BOOT_DISK_NAME.match(name)
        if not form:
            if name != args.boot:
                raise SystemExit(f'--boot-disk {name}: the name must be boot-c{{CPUS}}-m{{MIB}}.img')
            continue
        digest, size = sha256(directory / name)
        boot_disks.append({'cpus': int(form[1]), 'memory_mib': int(form[2]), 'file': name, 'bytes': size, 'sha256': digest})
    if boot_disks:
        manifest['boot_disks'] = boot_disks
    problems = malformed(manifest)
    if problems:
        raise SystemExit('; '.join(problems))
    (directory / 'manifest.json').write_text(json.dumps(manifest, indent=1) + '\n')
    print(f'{directory / "manifest.json"}: {manifest["id"]} ({manifest["name"]}, {", ".join(f"{r} {b}" for r, b in builds.items())})')
    return 0


def malformed(manifest):
    """What OsManifest.parse refuses (the same rules, so that a manifest written here is one the app reads)."""
    problems = []
    if manifest.get('schema') != 1:
        return ['not schema 1']
    if not isinstance(manifest.get('id'), str) or not PLAIN_NAME.match(manifest['id']):
        problems.append('id must be 1 to 64 of A-Z a-z 0-9 . _ - and start with a letter or digit')
    if not isinstance(manifest.get('product_version'), str):
        problems.append('no product_version')
    builds = manifest.get('builds')
    if not isinstance(builds, dict) or not builds:
        problems.append('no builds')
    files = manifest.get('files') if isinstance(manifest.get('files'), dict) else {}
    for part in PARTS:
        entry = files.get(part)
        if not isinstance(entry, dict):
            problems.append(f'no files.{part}')
            continue
        for key in ('name', 'packed'):
            if (key == 'name' or key in entry) and not (isinstance(entry.get(key), str) and PLAIN_NAME.match(entry[key])):
                problems.append(f'files.{part}.{key} is not a plain file name')
        if not isinstance(entry.get('bytes'), int) or entry['bytes'] <= 0:
            problems.append(f'files.{part}.bytes is missing')
        if not isinstance(entry.get('sha256'), str) or not re.fullmatch(r'[0-9a-f]{64}', entry['sha256']):
            problems.append(f'files.{part}.sha256 is not a SHA-256 in hex')
    boot_disks = manifest.get('boot_disks', [])
    if not isinstance(boot_disks, list):
        problems.append('boot_disks is not a list')
        boot_disks = []
    for entry in boot_disks:
        name = entry.get('file') if isinstance(entry, dict) else None
        if not isinstance(name, str) or not PLAIN_NAME.match(name):
            problems.append("a boot_disks entry's file is not a plain file name")
        elif not all(isinstance(entry.get(key), int) and entry[key] >= 1 for key in ('cpus', 'memory_mib')):
            problems.append(f'boot_disks: {name} needs cpus and memory_mib')
        elif 'bytes' in entry and not (isinstance(entry['bytes'], int) and entry['bytes'] > 0):
            problems.append(f'boot_disks: {name}.bytes is not a size')
        elif 'sha256' in entry and not (isinstance(entry['sha256'], str) and re.fullmatch(r'[0-9a-f]{64}', entry['sha256'])):
            problems.append(f'boot_disks: {name}.sha256 is not a SHA-256 in hex')
        elif name in (DISK_NAME, 'manifest.json') or name == (files.get('firmware') or {}).get('name'):
            problems.append(f'boot_disks: the name {name} is taken')
    if not problems:
        names = [files['firmware']['name'], files['boot']['name']]
        if names[0] == names[1] or DISK_NAME in names or 'manifest.json' in names:
            problems.append('the firmware and boot names must differ from each other, macos.img and manifest.json')
    return problems


def refusals(manifest, supported, allow_testing):
    """Why the app would not install this system (OsManifest.refusals): the builds against the list of supported ones."""
    accepted = ('supported', 'testing') if allow_testing else ('supported',)
    reasons = []
    own = (manifest.get('verdict') or {}).get('status')
    if own is not None and own not in accepted:
        reasons.append(f'the manifest\'s own verdict is "{own}" (check-ipsw.py did not accept the restore image)')
    version = manifest['product_version']
    entry = next((e for e in supported['entries'] if e.get('product_version') == version), None)
    if entry is None:
        known = [e.get('product_version') for e in supported['entries'] if e.get('status') == 'supported']
        return reasons + [f'macOS {version} is not in the list (supported: {", ".join(known) or "none"})']
    if entry.get('status') not in accepted:
        reasons.append(f'the list marks macOS {version} as {entry.get("status")}')
    roles = [(role, item.get('build')) for item in entry.get('builds', []) for role in item.get('roles', [])]
    for role, build in roles:
        have = manifest['builds'].get(role)
        if have is None:
            reasons.append(f'the manifest names no build for the role {role} (the list: {build})')
        elif have != build:
            reasons.append(f'{role} is build {have}; the list names {build} for macOS {version}')
    if not roles:
        reasons.append(f'the list names no builds for macOS {version}')
    return reasons


def check(args):
    directory = args.directory
    try:
        manifest = json.loads((directory / 'manifest.json').read_text())
        supported = json.loads(args.supported.read_text())
    except (OSError, ValueError) as error:
        print(f'system-manifest: {error}', file=sys.stderr)
        return 1
    reasons = malformed(manifest) if isinstance(manifest, dict) else ['not an object']
    if not reasons:
        reasons = refusals(manifest, supported, args.allow_testing)
    if not reasons:
        for part in PARTS:
            entry = manifest['files'][part]
            packed = entry.get('packed')
            if packed and (directory / packed).is_file():
                path, is_packed = directory / packed, True
                if 'packed_bytes' in entry and path.stat().st_size != entry['packed_bytes']:
                    reasons.append(f'{packed} is {path.stat().st_size} bytes; the manifest says {entry["packed_bytes"]}')
            elif (directory / entry['name']).is_file():
                path, is_packed = directory / entry['name'], False
                if path.stat().st_size != entry['bytes']:
                    reasons.append(f'{entry["name"]} is {path.stat().st_size} bytes; the manifest says {entry["bytes"]}')
            else:
                reasons.append(f'{(packed + " or ") if packed else ""}{entry["name"]} is not in this folder')
                continue
            if args.no_hash or reasons:
                continue
            try:
                digest, size = sha256(path, is_packed)
            except (OSError, EOFError, gzip.BadGzipFile) as error:
                reasons.append(f'{path.name}: {error}')
                continue
            if size != entry['bytes']:
                reasons.append(f'{path.name} holds {size} bytes; the manifest says {entry["bytes"]}')
            elif digest != entry['sha256']:
                reasons.append(f'{path.name} does not have the manifest\'s SHA-256')
    if not reasons:
        # The further boot disks: each listed one must be there, with the size and hash the manifest gives for it (if any).
        for entry in manifest.get('boot_disks', []):
            name = entry['file']
            path = directory / name
            if name == manifest['files']['boot']['name']:
                continue
            if not path.is_file():
                reasons.append(f"{name} is in the manifest's boot_disks and not in this folder")
            elif 'bytes' in entry and path.stat().st_size != entry['bytes']:
                reasons.append(f'{name} is {path.stat().st_size} bytes; the manifest says {entry["bytes"]}')
            elif 'sha256' in entry and not args.no_hash and sha256(path)[0] != entry['sha256']:
                reasons.append(f'{name} does not have the manifest\'s SHA-256')
    if reasons:
        print('NOT IMPORTABLE:')
        for reason in reasons:
            print(f'  {reason}')
        return 2
    print(f'importable: {manifest["id"]} ({manifest.get("name")}, {", ".join(f"{r} {b}" for r, b in manifest["builds"].items())})'
          + (' (hashes not checked)' if args.no_hash else ''))
    return 0


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    commands = parser.add_subparsers(dest='command', required=True)
    w = commands.add_parser('write')
    w.add_argument('--os-verdict', type=Path, required=True)
    w.add_argument('--kernel-verdict', type=Path, required=True)
    w.add_argument('--firmware', required=True)
    w.add_argument('--boot', required=True)
    w.add_argument('--disk', type=Path, required=True)
    w.add_argument('--packed')
    w.add_argument('--boot-disk', action='append', default=[])
    w.add_argument('--id')
    w.add_argument('--name')
    w.add_argument('directory', type=Path)
    c = commands.add_parser('check')
    c.add_argument('--supported', type=Path, default=HERE / 'supported-macos.json')
    c.add_argument('--allow-testing', action='store_true')
    c.add_argument('--no-hash', action='store_true')
    c.add_argument('directory', type=Path)
    args = parser.parse_args()
    return write(args) if args.command == 'write' else check(args)


if __name__ == '__main__':
    sys.exit(main())
