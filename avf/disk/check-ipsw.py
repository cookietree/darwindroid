#!/usr/bin/env python3
# SPDX-FileCopyrightText: 2026 DarwinDroid contributors
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Which macOS is in a restore image, and is it one this project is known to boot (avf/docs/reports/macos-versions.md)?

    check-ipsw.py [--manifest supported-macos.json] [--role os|kernel]... [--allow-testing] [--json] IPSW_OR_DIR

IPSW_OR_DIR is an IPSW (a zip: only BuildManifest.plist and Restore.plist are read out of it, through the zip's directory at the end
of the file, so a 17 GB image costs a few megabytes of reads), a directory an IPSW was extracted into, or one of the two plists.
Prints the ProductVersion and build, the device classes the image restores, and for each role of supported-macos.json (os: the
System volume and cryptexes; kernel: the virtual Mac's kernel collection and DeviceTree) whether this image is the build the
manifest names for it and has that role's components.

Exit status: 0 the build is in the manifest with status "supported" (and has every --role asked for); 2 it is not (an unknown
build, an unknown version, another status, a role it cannot fill); 1 the image could not be read. The app refuses on 2: a build the
manifest does not name has other kexts than the kernel collection was checked against and another shared cache than the Metal
plugin's hooks were written for, and nothing here can tell whether it boots.

Standard library only: this also has to run where the image is built on the user's side.
"""
import argparse
import json
import plistlib
import sys
import zipfile
from pathlib import Path

HERE = Path(__file__).resolve().parent
PLISTS = ('BuildManifest.plist', 'Restore.plist')
# A universal Mac image's BuildManifest is some tens of megabytes; a member claiming more is not one (and a zip can lie about much).
MAX_PLIST = 256 << 20
VM_DEVICE_CLASS = 'vma2macosap'   # Virtualization.framework's Mac (VirtualMac2,1): the identity whose kernel collection the VM boots


class Unreadable(Exception):
    pass


def member(names, wanted):
    """The archive's WANTED: at the root, as Apple's images have it, else the shallowest path that ends in it."""
    if wanted in names:
        return wanted
    nested = sorted((n for n in names if n.endswith('/' + wanted)), key=lambda n: (n.count('/'), n))
    return nested[0] if nested else None


def parse(data, where):
    try:
        value = plistlib.loads(data)
    except Exception as error:   # plistlib raises several kinds (InvalidFileException, ExpatError, ValueError...)
        raise Unreadable(f'{where}: not a property list ({error})') from None
    if not isinstance(value, dict):
        raise Unreadable(f'{where}: not a dictionary')
    return value


def read_plists(path):
    """{name: dictionary} of the PLISTS found in PATH (an IPSW, a directory or one plist), and what PATH was."""
    path = Path(path)
    found = {}
    if path.is_dir():
        for name in PLISTS:
            candidates = [path / name] if (path / name).is_file() else sorted(path.glob(f'*/{name}'))
            if candidates:
                if candidates[0].stat().st_size > MAX_PLIST:
                    raise Unreadable(f'{candidates[0]}: too large for a {name}')
                found[name] = parse(candidates[0].read_bytes(), candidates[0])
        kind = 'directory'
    elif not path.is_file():
        raise Unreadable(f'{path}: no such file or directory')
    elif zipfile.is_zipfile(path):
        try:
            with zipfile.ZipFile(path) as archive:
                names = set(archive.namelist())
                for name in PLISTS:
                    inside = member(names, name)
                    if inside is None:
                        continue
                    if archive.getinfo(inside).file_size > MAX_PLIST:
                        raise Unreadable(f'{path}: {inside} is too large for a {name}')
                    with archive.open(inside) as handle:
                        data = handle.read(MAX_PLIST + 1)   # bounded whatever the directory said
                    if len(data) > MAX_PLIST:
                        raise Unreadable(f'{path}: {inside} is too large for a {name}')
                    found[name] = parse(data, f'{path}:{inside}')
        except (zipfile.BadZipFile, OSError, RuntimeError, NotImplementedError) as error:
            raise Unreadable(f'{path}: {error}') from None
        kind = 'ipsw'
    else:
        if path.stat().st_size > MAX_PLIST:
            raise Unreadable(f'{path}: neither a zip nor a property list')
        value = parse(path.read_bytes(), path)
        # Told apart by content, not by file name: the app hands over a content URI's copy under a name of its own.
        found['BuildManifest.plist' if 'BuildIdentities' in value else 'Restore.plist'] = value
        kind = 'plist'
    if not found:
        raise Unreadable(f'{path}: no {" or ".join(PLISTS)} (not a restore image)')
    return found, kind


def text(value):
    return value if isinstance(value, str) else None


def describe(plists):
    """What the two plists say: the version, the build, and per device class the components its identities carry."""
    build_manifest = plists.get('BuildManifest.plist', {})
    restore = plists.get('Restore.plist', {})
    info = {'product_version': text(build_manifest.get('ProductVersion')) or text(restore.get('ProductVersion')),
            'build': text(build_manifest.get('ProductBuildVersion')) or text(restore.get('ProductBuildVersion')),
            'product_types': [], 'device_classes': {}, 'sources': sorted(plists)}
    for name, other in (('ProductVersion', 'product_version'), ('ProductBuildVersion', 'build')):
        a, b = text(build_manifest.get(name)), text(restore.get(name))
        if a and b and a != b:
            raise Unreadable(f'BuildManifest.plist says {name} {a}, Restore.plist says {b}')
    types = build_manifest.get('SupportedProductTypes') or restore.get('SupportedProductTypes') or []
    if isinstance(types, list):
        info['product_types'] = sorted(t for t in types if isinstance(t, str))
    identities = build_manifest.get('BuildIdentities')
    for identity in identities if isinstance(identities, list) else []:
        if not isinstance(identity, dict):
            continue
        details = identity.get('Info') if isinstance(identity.get('Info'), dict) else {}
        device_class = text(details.get('DeviceClass'))
        if not device_class:
            continue
        components = identity.get('Manifest') if isinstance(identity.get('Manifest'), dict) else {}
        entry = info['device_classes'].setdefault(device_class.lower(), {'components': set(), 'variants': set()})
        entry['components'].update(c for c in components if isinstance(c, str))
        if text(details.get('Variant')):
            entry['variants'].add(details['Variant'])
    # Restore.plist alone still names the device classes (DeviceMap's BoardConfig), without their components.
    device_map = restore.get('DeviceMap')
    for device in device_map if isinstance(device_map, list) else []:
        board = text(device.get('BoardConfig')) if isinstance(device, dict) else None
        if board:
            info['device_classes'].setdefault(board.lower(), {'components': None, 'variants': set()})
    if not info['product_version'] or not info['build']:
        raise Unreadable('no ProductVersion and ProductBuildVersion in the image\'s plists')
    return info


def load_manifest(path):
    try:
        manifest = json.loads(Path(path).read_text())
    except (OSError, ValueError) as error:
        raise Unreadable(f'{path}: {error}') from None
    if manifest.get('schema') != 1 or not isinstance(manifest.get('entries'), list):
        raise Unreadable(f'{path}: not a supported-macos.json of schema 1')
    return manifest


def judge(info, manifest, wanted_roles, allow_testing):
    """The verdict as a dictionary: status (supported, testing, broken, retired, unknown-build, unknown-version), the entry's id,
    the roles this image fills and why it falls short, if it does."""
    version, build = info['product_version'], info['build']
    verdict = {'status': 'unknown-version', 'entry': None, 'roles': {}, 'reasons': [], 'known_builds': []}
    same_version = [e for e in manifest['entries'] if e.get('product_version') == version]
    for entry in manifest['entries']:
        listed = [b for b in entry.get('builds', []) if b.get('build') == build]
        if not listed:
            continue
        verdict.update(status=entry.get('status', 'broken'), entry=entry.get('id'))
        for item in listed:
            device_class = (item.get('device_class') or '').lower()
            have = info['device_classes'].get(device_class)
            for role in item.get('roles', []):
                if have is None:
                    state = f'no identity of device class {device_class} in this image'
                elif have['components'] is None:
                    state = 'ok (components not checked: no BuildManifest.plist)'
                else:
                    missing = [c for c in item.get('components', []) if c not in have['components']]
                    state = 'ok' if not missing else 'missing ' + ', '.join(missing)
                verdict['roles'][role] = {'device_class': device_class, 'state': state}
        # The roles of this release this image does not fill come from the entry's other builds.
        for item in entry.get('builds', []):
            for role in item.get('roles', []):
                verdict['roles'].setdefault(role, {'device_class': (item.get('device_class') or '').lower(),
                                                   'state': f'from build {item.get("build")}, another image'})
        break
    else:
        if same_version:
            verdict['status'] = 'unknown-build'
            verdict['known_builds'] = sorted({b.get('build') for e in same_version for b in e.get('builds', [])})
            verdict['reasons'].append(f'macOS {version} is known as build {", ".join(verdict["known_builds"])}, not {build}')
        else:
            known = sorted({e.get('product_version') for e in manifest['entries'] if e.get('status') == 'supported'})
            verdict['reasons'].append(f'macOS {version} is not in the manifest (supported: {", ".join(known) or "none"})')
    if verdict['entry']:
        if verdict['status'] != 'supported' and not (verdict['status'] == 'testing' and allow_testing):
            verdict['reasons'].append(f'the manifest marks {verdict["entry"]} as {verdict["status"]}')
        bad = [f'{role}: {r["state"]}' for role, r in verdict['roles'].items()
               if not r['state'].startswith('ok') and not r['state'].startswith('from build')]
        verdict['reasons'] += bad
        for role in wanted_roles:
            state = verdict['roles'].get(role, {'state': 'the manifest has no such role for this release'})['state']
            if not state.startswith('ok') and f'{role}: {state}' not in verdict['reasons']:
                verdict['reasons'].append(f'{role}: {state}')
    verdict['ok'] = not verdict['reasons']
    return verdict


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument('--manifest', type=Path, default=HERE / 'supported-macos.json')
    parser.add_argument('--role', action='append', default=[], help='a role this image must fill (os, kernel); may repeat')
    parser.add_argument('--allow-testing', action='store_true', help='accept an entry of status "testing" too')
    parser.add_argument('--json', action='store_true', help='print one JSON object instead of text (for the app)')
    parser.add_argument('image', metavar='IPSW_OR_DIR')
    args = parser.parse_args()
    try:
        plists, kind = read_plists(args.image)
        info = describe(plists)
        verdict = judge(info, load_manifest(args.manifest), args.role, args.allow_testing)
    except Unreadable as error:
        if args.json:
            print(json.dumps({'ok': False, 'status': 'unreadable', 'reasons': [str(error)]}))
        else:
            print(f'check-ipsw: {error}', file=sys.stderr)
        return 1
    classes = {name: {'components': sorted(c['components']) if c['components'] is not None else None, 'variants': sorted(c['variants'])}
               for name, c in sorted(info['device_classes'].items())}
    if args.json:
        print(json.dumps({**verdict, 'kind': kind, 'product_version': info['product_version'], 'build': info['build'],
                          'product_types': info['product_types'], 'device_classes': classes, 'sources': info['sources']}))
        return 0 if verdict['ok'] else 2
    print(f'ProductVersion: {info["product_version"]}')
    print(f'Build: {info["build"]}')
    print(f'Read from: {", ".join(info["sources"])} ({kind})')
    if info['product_types']:
        print(f'Product types: {", ".join(info["product_types"])}')
    names = list(classes)
    print(f'Device classes: {", ".join(names[:12])}{f" and {len(names) - 12} more" if len(names) > 12 else ""}'
          if names else 'Device classes: none listed')
    print(f'Virtual Mac identity ({VM_DEVICE_CLASS}): {"yes" if VM_DEVICE_CLASS in classes else "no"}')
    for role, state in sorted(verdict['roles'].items()):
        print(f'Role {role} ({state["device_class"]}): {state["state"]}')
    label = verdict['status'] + (f' ({verdict["entry"]})' if verdict['entry'] else '')
    if verdict['ok']:
        print(f'Status: {label}')
    elif verdict['status'] == 'supported':   # the build is fine; this image falls short of it, or of a --role
        print(f'Status: NOT USABLE AS ASKED: build {info["build"]} is in the manifest ({verdict["entry"]}), but')
    else:
        print(f'Status: NOT SUPPORTED: {label}')
    for reason in verdict['reasons']:
        print(f'  {reason}')
    return 0 if verdict['ok'] else 2


if __name__ == '__main__':
    sys.exit(main())
