#!/usr/bin/env python3
# SPDX-FileCopyrightText: 2026 DarwinDroid contributors
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Collects the third-party notices for libnmb.so and libddgpu.so into one directory, which avf/app/build.sh packages as the APK's
assets/licenses/. build-android.sh runs it at its end (PINS=licensed) with everything it just built from; every licence text is
copied from where it came, never written here:

  metal2vulkan/   LICENSE, LICENSE-LGPL-3.0, LICENSE-GPL-3.0, LICENSE-GPL-2.0 of the pinned metal2vulkan tree
  AdrenoMetal/    LICENSE of the pinned AdrenoMetal tree
  crates/         the licence files of each crates.io package linked into libnmb.so (cargo metadata for the Android target,
                  normal dependencies from the root, proc macros and build-only dependencies left out)
  rust/           the toolchain's share/doc/rust: COPYRIGHT-library.html (the standard library's notices) and licenses/
  ndk/            the NDK's sysroot NOTICE (bionic: crtbegin_so.o, crtend_so.o) and toolchain NOTICE (libunwind, compiler-rt)

and writes README.txt (what is in which library, under which licence, with the crate list) and SOURCE-AND-RELINKING.txt (the pinned
commits, the patches with their hashes, how to rebuild libnmb.so and put it back into the APK).

  collect-licenses.py --out DIR --metadata cargo-metadata.json --m2v DIR --am DIR --rust-doc DIR --ndk DIR \\
      --m2v-source "URL PIN" --am-source "URL PIN" --lock FILE --toolchain NAME --ndk-revision REV --runtime-id ID \\
      --ours DIR --upstream-label TEXT --patch FILE [--patch FILE ...]
"""
import argparse
import hashlib
import json
import os
import re
import shutil
import sys
from pathlib import Path

LICENCE_FILE = re.compile(r'^(LICEN[CS]E|COPYING|NOTICE|UNLICENSE|COPYRIGHT|AUTHORS)([-._].*)?$', re.IGNORECASE)
TARGET = 'aarch64-linux-android'


def sha256(path):
    return hashlib.sha256(Path(path).read_bytes()).hexdigest()


def copy(source, destination):
    destination.parent.mkdir(parents=True, exist_ok=True)
    shutil.copyfile(source, destination)


def need(path, what):
    if not path.is_file():
        sys.exit(f'collect-licenses: {what} missing: {path}')
    return path


def linked_packages(metadata):
    """The packages whose code ends up in the cdylib: normal dependencies of the root for the target, without proc macros."""
    packages = {p['id']: p for p in metadata['packages']}
    nodes = {n['id']: n for n in metadata['resolve']['nodes']}
    root = metadata['resolve']['root']
    seen, todo = set(), [root]
    while todo:
        current = todo.pop()
        if current in seen:
            continue
        package = packages[current]
        if any('proc-macro' in t['kind'] for t in package['targets']):
            continue
        seen.add(current)
        for dep in nodes[current]['deps']:
            if any(kind['kind'] is None for kind in dep['dep_kinds']):
                todo.append(dep['pkg'])
    seen.discard(root)
    return sorted((packages[i] for i in seen), key=lambda p: (p['name'], p['version']))


def spdx_of(path):
    head = path.read_text(errors='replace')[:400]
    # REUSE-IgnoreStart
    found = re.search(r'SPDX-License-Identifier:\s*(.+?)\s*(\*/)?$', head, re.MULTILINE)
    # REUSE-IgnoreEnd
    return found.group(1).strip() if found else None


def main():
    a = argparse.ArgumentParser(description=__doc__.split('\n')[0])
    for name in ('out', 'metadata', 'm2v', 'am', 'rust-doc', 'ndk', 'm2v-source', 'am-source', 'lock', 'toolchain', 'ndk-revision',
                 'runtime-id', 'ours', 'upstream-label'):
        a.add_argument('--' + name, required=True)
    a.add_argument('--patch', action='append', default=[])
    args = a.parse_args()
    out = Path(args.out)
    if out.exists():
        shutil.rmtree(out)
    out.mkdir(parents=True)
    m2v, am, rust_doc, ndk = Path(args.m2v), Path(args.am), Path(args.rust_doc), Path(args.ndk)

    for name in ('LICENSE', 'LICENSE-LGPL-3.0', 'LICENSE-GPL-3.0', 'LICENSE-GPL-2.0'):
        copy(need(m2v / name, 'metal2vulkan licence'), out / 'metal2vulkan' / name)
    copy(need(am / 'LICENSE', 'AdrenoMetal licence'), out / 'AdrenoMetal' / 'LICENSE')
    not_mit = sorted(p.name for p in (am / 'bridge').glob('*.rs') if spdx_of(p) not in (None, 'MIT'))
    no_spdx = sorted(p.name for p in (am / 'bridge').glob('*.rs') if spdx_of(p) is None)

    copy(need(rust_doc / 'COPYRIGHT-library.html', "the Rust toolchain's library notices"), out / 'rust' / 'COPYRIGHT-library.html')
    if (rust_doc / 'licenses').is_dir():
        shutil.copytree(rust_doc / 'licenses', out / 'rust' / 'licenses')
    copy(need(ndk / 'toolchains/llvm/prebuilt/linux-x86_64/sysroot/NOTICE', 'NDK sysroot NOTICE'), out / 'ndk' / 'sysroot-NOTICE')
    copy(need(ndk / 'toolchains/llvm/prebuilt/linux-x86_64/NOTICE', 'NDK toolchain NOTICE'), out / 'ndk' / 'toolchain-NOTICE')

    metadata = json.loads(Path(args.metadata).read_text())
    rows, missing = [], []
    for package in linked_packages(metadata):
        if package['source'] is None:   # path dependencies: the metal2vulkan crates
            rows.append(f"  {package['name']} {package['version']}: {package.get('license') or '?'} (metal2vulkan/, part of the "
                        'translator source)')
            continue
        directory = Path(package['manifest_path']).parent
        files = sorted(p for p in directory.iterdir() if p.is_file() and LICENCE_FILE.match(p.name))
        target = out / 'crates' / f"{package['name']}-{package['version']}"
        for f in files:
            copy(f, target / f.name)
        listed = ', '.join(f.name for f in files) if files else 'no licence file in the crate'
        if not files:
            missing.append(f"{package['name']} {package['version']}")
        rows.append(f"  {package['name']} {package['version']}: {package.get('license') or '?'} ({listed})")

    m2v_url, m2v_pin = args.m2v_source.split()
    am_url, am_pin = args.am_source.split()
    ours = Path(args.ours).resolve()
    patches = []
    for p in map(Path, args.patch):
        origin = f'avf/gpu/nmb/patches/{p.name}' if p.resolve().parent == ours else f'{args.upstream_label}{p.name}'
        patches.append(f'  {sha256(p)[:16]}  {origin}')

    readme = f"""Third-party notices for the native libraries of this APK (lib/arm64-v8a/). Collected by avf/gpu/nmb/collect-licenses.py
from the trees, crates, toolchain and NDK the libraries were built from.

libnmb.so is the NativeMetal bridge of AdrenoMetal {am_pin[:7]} built as one Android library with the metal2vulkan
translator and runtime of metal2vulkan {m2v_pin[:7]} (avf/gpu/nmb/build-android.sh, PINS=licensed). It contains:

- metal2vulkan, licensed GPL-2.0-or-later OR LGPL-3.0-or-later. This APK distributes it under LGPL-3.0-or-later.
  Texts in metal2vulkan/: LICENSE (the dual-licence statement), LICENSE-LGPL-3.0, LICENSE-GPL-3.0 (which LGPL-3.0 builds on),
  LICENSE-GPL-2.0. This covers the metal2vulkan crates, the bridge files under the same licence
  ({', '.join(not_mit) if not_mit else 'none'}), and the patches applied to metal2vulkan.
  How to get the source and rebuild or replace libnmb.so: SOURCE-AND-RELINKING.txt.
- the AdrenoMetal bridge (bridge/*.rs, its shaders and patches): MIT, text in AdrenoMetal/LICENSE.
- crates from crates.io, linked statically; each crate's own licence files are in crates/NAME-VERSION/. Where a crate offers a
  choice, its MIT terms are the ones used here.
{chr(10).join(rows)}
- the Rust standard library, linked statically: rust/COPYRIGHT-library.html (the toolchain's own notice for the library) and
  rust/licenses/. Toolchain: {args.toolchain}.
- start-up objects and runtime pieces from Android NDK {args.ndk_revision}: ndk/sysroot-NOTICE (bionic, crtbegin_so.o and
  crtend_so.o) and ndk/toolchain-NOTICE (LLVM libunwind and compiler-rt builtins).

libddgpu.so is DarwinDroid's remote GPU server (avf/gpu/remote/app/ddgpu.c, BSD-2-Clause-Patent). It links libnmb.so dynamically and
contains the same NDK start-up objects (ndk/).
"""
    if missing:
        readme += f"\nCrates without a licence file of their own (their declared licence is listed above): {', '.join(missing)}.\n"
    if no_spdx:
        readme += f"\nBridge sources without an SPDX line (covered by AdrenoMetal/LICENSE): {', '.join(no_spdx)}.\n"
    (out / 'README.txt').write_text(readme)

    source = f"""Source and relinking for libnmb.so (LGPL-3.0-or-later for its metal2vulkan part; see README.txt).

The Corresponding Source of libnmb.so is these two trees at these commits, with the patches below applied in this order, built
with the lock file, toolchain and NDK below:

  {m2v_url} {m2v_pin}
      the translator and runtime (crates/metal2vulkan, crates/metal2vulkan-air, crates/metal2vulkan-runtime)
  {am_url} {am_pin}
      the bridge (bridge/, shaders/)

Patches on metal2vulkan, then on AdrenoMetal (sha256 prefix, where the patch lives):
{chr(10).join(patches)}

Cargo.lock: avf/gpu/nmb/licensed.Cargo.lock (sha256 {sha256(args.lock)[:16]})
Toolchain:  {args.toolchain}
NDK:        {args.ndk_revision}
NMB_RUNTIME_ID: {args.runtime_id}

The patches, the lock file and the build script are in the avf/gpu/nmb directory of the DarwinDroid source, together with this APK's
other sources. A released APK has beside it, on the same release page, libnmb-source-{args.runtime_id[:12]}.tar.gz: the two trees
above with the patches applied, the lock file and avf/gpu/nmb (avf/gpu/nmb/source-archive.sh makes it).

Rebuilding libnmb.so (Linux x86-64 with Android NDK r28c, rustup and LLVM's llvm-as 21):

  PINS=licensed bash avf/gpu/nmb/build-android.sh OUT

The script fetches the two commits above into $GPU_SRC (default /opt/darwindroid/gpu-src), applies the patches, and writes
OUT/arm64-v8a/libnmb.so. To build a modified libnmb.so, change the fetched trees after the script has patched them, or add a patch
to avf/gpu/nmb/patches/, and run it again.

Replacing libnmb.so in the APK: libddgpu.so loads libnmb.so by its SONAME (libnmb.so) and calls only the C functions declared in
AdrenoMetal's bridge/NativeMetalObjects.h, so any libnmb.so that keeps those functions works in its place. Either put it next to
libddgpu.so and rebuild the APK, which signs it with your own key:

  GPU_LIBS=DIR avf/app/build.sh

or replace lib/arm64-v8a/libnmb.so in this APK yourself: store it uncompressed (zip -0), align it (zipalign -P 16 4) and sign the
APK again (apksigner). An APK signed with a different key installs after the old one is uninstalled.
"""
    (out / 'SOURCE-AND-RELINKING.txt').write_text(source)
    count = sum(1 for _ in out.rglob('*') if _.is_file())
    print(f'collect-licenses: {count} files in {out}' + (f' ({len(missing)} crates without a licence file)' if missing else ''))


if __name__ == '__main__':
    main()
