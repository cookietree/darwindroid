#!/usr/bin/env python3
# SPDX-FileCopyrightText: 2026 DarwinDroid contributors
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""The boot disk of the Android AVF VM for the k27 kernel collection: macOS-DroidVM's layout (scripts/run-macos-vm.py
build_boot_disk: the boot loader as BOOTAA64.EFI, DarwinBoot.efi, the kernel collection, its trust cache, the Data seed and the ADT in the
boot loader's payload folder, and its configuration file) with the ADT of the AVF VM (avf/adt/make-avf-adt.py) and AVF's kernel arguments.

    make-avf-boot.py --workspace /opt/darwindroid/macOS-DroidVM --fdt vm.dtb --output out/avf-boot [--kernel-arg NAME=VALUE ...]

The FDT must come from the VM configuration that will boot the disk (vm run --dump-device-tree), since the ADT copies its RAM size,
CPUs, COM ports and PCI interrupts. Before a Data volume exists (the first milestone: the kernel's log on the console), the Data
seed is a small empty placeholder.

For the GUI: --display adds the ADT's /arm-io/display (compatible paravirtualizedgraphics,gpu, as vma2's), which DroidVMDisplay
drives over the firmware's framebuffer (the VM needs darwindroid.fb=WxH and edk2 patch 0002). --gpu-bundle BUNDLE puts the CDHashes of
the bundle's Mach-O files into the boot's trust cache, as an owner module before Apple's (the trust cache is built here: cdhash
and owner_trust_bundle below), so that platform processes such as WindowServer may map a Metal plugin in /Library/GPUBundles
(avf/disk/stage-avf-disk.py --gpu-bundle). With a GPU bundle the line also gets avf-gpu-ws=2 (WS2 part 5, gpu-app-renderer.md
"WS2 part 5"): WindowServer then tries the tablet's GPU through the app (port 5100, a gate of 5 s) without a flag file, and falls back
to AVFSoftMetal when the app does not answer; --kernel-arg avf-gpu-ws=VALUE chooses otherwise and --kernel-arg drop:avf-gpu-ws
leaves it out. It gets avf-gpu-apps=1 too (gpu-app-renderer.md, "The apps' Metal device"; xnu patch 0008): the apps on AVFRemoteMetal's
apps.txt (Weather, Games) then get the tablet's GPU as their Metal device through the app's pool of ports (5101-5104), and no device
when the app does not answer; avf-gpu-apps=0 or drop:avf-gpu-apps likewise. With --display it gets droidvm-display-hz=60 (see
below), unless a --kernel-arg names another rate.
"""
import argparse
import importlib.util
import json
import os
from pathlib import Path
import hashlib
import shutil
import struct
import uuid

HERE = Path(__file__).resolve().parent
# droidvm-app.py's REQUIRED_ARGS (macOS-DroidVM 524d27b), which the board's kernel_args do not carry: launchd needs the first three,
# the timeouts suit a vCPU the host may not run for a while, and droidvm-timebase-hz makes the kernel present its 24 MHz timebase
# (here over GenieZone's 13 MHz counter) to userspace.
REQUIRED_ARGS = ['mac-amfi-launch-permissive=1', 'malloc-ranges-off=1', 'arm64_maxoffset=0x7FFE000000', 'ml-timeout-lock-scale=40',
                 'ml-timeout-debug-ack-scale=100', 'droidvm-timebase-hz=24000000']


# Formats, written here from public sources only: XNU osfmk/kern/cs_blobs.h (the CSMAGIC_*, CSSLOT_* and CS_HASHTYPE_* constants,
# the SuperBlob/BlobIndex and CodeDirectory field layouts, CS_CDHASH_LEN); XNU bsd/kern/ubc_subr.c (which CodeDirectory the kernel
# trusts when there are several: the highest of SHA-1 < SHA-256-truncated < SHA-256 < SHA-384); XNU osfmk/kern/trustcache.h
# (trust_cache_module1 and trust_cache_entry1, entries sorted by cdhash) and bsd/sys/trust_caches.h (trust_cache_offsets_t: a count,
# then each module's offset from the start); <mach-o/loader.h> and <mach-o/fat.h> (Mach-O and fat headers). The version 2 entry,
# trust_cache_entry1 plus a constraint category byte and a reserved byte (24 bytes), was read off Apple's file: each module's
# entry count times 24 bytes ends exactly at the next module's offset.
MH_MAGIC_64 = 0xfeedfacf                     # little-endian on arm64
LC_CODE_SIGNATURE = 0x1d
FAT_MAGIC, FAT_MAGIC_64 = 0xcafebabe, 0xcafebabf   # big-endian
CPU_TYPE_ARM64 = 0x0100000c
CPU_SUBTYPE_MASK, CPU_SUBTYPE_ARM64E = 0xff000000, 2
CSMAGIC_EMBEDDED_SIGNATURE, CSMAGIC_CODEDIRECTORY = 0xfade0cc0, 0xfade0c02
CSSLOT_CODEDIRECTORY, CSSLOT_ALTERNATE_CODEDIRECTORIES, CSSLOT_ALTERNATE_CODEDIRECTORY_MAX = 0, 0x1000, 5
CS_HASHTYPE_SHA1, CS_HASHTYPE_SHA256, CS_HASHTYPE_SHA256_TRUNCATED, CS_HASHTYPE_SHA384 = 1, 2, 3, 4
CS_CDHASH_LEN = 20
CS_HASH = {CS_HASHTYPE_SHA1: hashlib.sha1, CS_HASHTYPE_SHA256: hashlib.sha256, CS_HASHTYPE_SHA256_TRUNCATED: hashlib.sha256,
           CS_HASHTYPE_SHA384: hashlib.sha384}
CS_HASH_RANK = [CS_HASHTYPE_SHA1, CS_HASHTYPE_SHA256_TRUNCATED, CS_HASHTYPE_SHA256, CS_HASHTYPE_SHA384]   # weakest first
# The owner module's UUID is uuid5 of this namespace and its sorted CDHashes in hex, so the same hashes always give the same file.
# The value is arbitrary (a random UUID chosen for this project); it only has to be unique among the trust cache's modules.
OWNER_MODULE_NAMESPACE = uuid.UUID('fea88a3e-4c6a-4c0b-ae15-1a596106a8d3')


def arm64_slice(data):
    """(start, end) of the arm64 Mach-O image in data: the whole file if it is a thin 64-bit arm64 or arm64e Mach-O, the arm64e
    slice of a fat file (the slice an arm64e process such as WindowServer maps; a fat file without one gives None), else None."""
    if len(data) >= 8 and struct.unpack_from('<II', data) == (MH_MAGIC_64, CPU_TYPE_ARM64):
        return 0, len(data)
    if len(data) < 8:
        return None
    magic, count = struct.unpack_from('>II', data)
    if magic not in (FAT_MAGIC, FAT_MAGIC_64) or count > 64:     # 0xcafebabe is also a Java class file, whose second word is large
        return None
    form, base = ('>IIIII', 8) if magic == FAT_MAGIC else ('>IIQQII', 8)
    for k in range(count):
        at = base + k * struct.calcsize(form)
        if at + struct.calcsize(form) > len(data):
            return None
        cputype, cpusubtype, offset, size = struct.unpack_from(form, data, at)[:4]
        if cputype == CPU_TYPE_ARM64 and cpusubtype & ~CPU_SUBTYPE_MASK == CPU_SUBTYPE_ARM64E:
            if offset + size > len(data) or struct.unpack_from('<II', data, offset) != (MH_MAGIC_64, CPU_TYPE_ARM64):
                return None
            return offset, offset + size
    return None


def cdhash(path):
    """The CDHash of a signed arm64 Mach-O, as the trust cache records it, or None for any other file (not a Mach-O, not arm64,
    unsigned). With several CodeDirectories (codesign's SHA-1 one plus a SHA-256 alternate), the kernel uses the one with the
    strongest hash type, so its hash is the one the trust cache must hold: in practice the SHA-256 one, which is why
    owner_trust_bundle records every entry as CS_HASHTYPE_SHA256."""
    data = Path(path).read_bytes()
    image = arm64_slice(data)
    if image is None:
        return None
    start, end = image
    macho = data[start:end]
    if len(macho) < 32:
        return None
    ncmds, sizeofcmds = struct.unpack_from('<II', macho, 16)
    at, signature = 32, None                 # load commands follow mach_header_64 (32 bytes)
    for _ in range(ncmds):
        if at + 8 > min(len(macho), 32 + sizeofcmds):
            return None
        cmd, cmdsize = struct.unpack_from('<II', macho, at)
        if cmd == LC_CODE_SIGNATURE and cmdsize >= 16:
            dataoff, datasize = struct.unpack_from('<II', macho, at + 8)
            signature = macho[dataoff:dataoff + datasize]
            break
        if cmdsize < 8:
            return None
        at += cmdsize
    if not signature or len(signature) < 12:
        return None
    magic, length, count = struct.unpack_from('>III', signature)
    if magic != CSMAGIC_EMBEDDED_SIGNATURE or 12 + 8 * count > len(signature):
        return None
    best = None
    for k in range(count):
        slot, offset = struct.unpack_from('>II', signature, 12 + 8 * k)
        if slot != CSSLOT_CODEDIRECTORY and not 0 <= slot - CSSLOT_ALTERNATE_CODEDIRECTORIES < CSSLOT_ALTERNATE_CODEDIRECTORY_MAX:
            continue
        if offset + 40 > len(signature):
            continue
        cd_magic, cd_length = struct.unpack_from('>II', signature, offset)
        hash_type = signature[offset + 37]    # CodeDirectory.hashType: after nine 32-bit words and hashSize
        if cd_magic != CSMAGIC_CODEDIRECTORY or hash_type not in CS_HASH or offset + cd_length > len(signature):
            continue
        if best is None or CS_HASH_RANK.index(hash_type) > CS_HASH_RANK.index(best[0]):
            best = hash_type, signature[offset:offset + cd_length]
    if best is None:
        return None
    hash_type, blob = best
    return CS_HASH[hash_type](blob).digest()[:CS_CDHASH_LEN]


def owner_trust_bundle(hashes, original):
    """original (the boot's trust cache file: a module count, each module's offset, then the modules) with one more module first,
    holding hashes: the same module version as Apple's, a UUID derived from the hashes, the entries sorted by cdhash (XNU looks
    them up by binary search), each a SHA-256 CDHash with no flags and constraint category 0. Apple's modules follow unchanged."""
    count, = struct.unpack_from('<I', original)
    offsets = struct.unpack_from(f'<{count}I', original, 4)
    modules = [original[offset:end] for offset, end in zip(offsets, offsets[1:] + (len(original),))]
    version, = struct.unpack_from('<I', modules[0])
    tail = {1: b'', 2: bytes(2)}[version]    # v1: cdhash, hash type, flags; v2 adds the constraint category and a reserved byte
    entries = sorted(set(hashes))
    module_uuid = uuid.uuid5(OWNER_MODULE_NAMESPACE, ''.join(h.hex() for h in entries))
    if module_uuid.bytes in {module[4:20] for module in modules}:
        raise SystemExit(f'owner module UUID {module_uuid} is already in the trust cache')
    own = struct.pack('<I16sI', version, module_uuid.bytes, len(entries))
    own += b''.join(h + bytes([CS_HASHTYPE_SHA256, 0]) + tail for h in entries)
    modules.insert(0, own)
    header_size = 4 + 4 * len(modules)
    out = struct.pack('<I', len(modules))
    at = header_size
    for module in modules:
        out += struct.pack('<I', at)
        at += len(module)
    return out + b''.join(modules)


def load_adt_tool():
    spec = importlib.util.spec_from_file_location('make_avf_adt', HERE.parent / 'adt/make-avf-adt.py')
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument('--workspace', type=Path, required=True, help='the macOS-DroidVM checkout (avf/k27/build.sh done)')
    parser.add_argument('--fdt', type=Path, required=True, help='the VM FDT: vm run --dump-device-tree')
    parser.add_argument('--output', type=Path, required=True, help='directory for boot.img, kernel.macho.adt and boot.json')
    parser.add_argument('--product', type=Path, default=HERE / 'product-avf.json')
    parser.add_argument('--data-seed', type=Path, default=None, help='the Data volume seed (default: an empty placeholder)')
    parser.add_argument('--kernel-arg', action='append', default=[], help='extra kernel argument NAME[=VALUE] (drop:NAME removes one)')
    parser.add_argument('--root-uuid', default=os.environ.get('MACOS_ROOT_UUID', '00000000-0000-0000-0000-000000000000'))
    parser.add_argument('--cpu-regs', default='0',
                        help='FDT CPU reg values to start, comma separated, or "all" (at most eight; the FDT must come '
                             'from a VM with that many vCPUs: vm run --cpu-topology match_host). Default: the boot CPU only')
    parser.add_argument('--cpu-types', default=None,
                        help='cluster type of each CPU started, E or P, in order (default: the first half E, the rest P; '
                             'one CPU: P). sched_amp runs utility and background QoS work only with an E core')
    parser.add_argument('--display', action='store_true', help='add /arm-io/display for DroidVMDisplay (the GUI)')
    parser.add_argument('--gpu-bundle', type=Path, action='append', default=[],
                        help='a Metal plugin bundle whose Mach-O files the trust cache should hold (avf/metal/build.sh)')
    args = parser.parse_args()

    ws = args.workspace.resolve()
    product = json.loads(args.product.read_text())
    output = args.output.resolve()
    output.mkdir(parents=True, exist_ok=True)
    adt_tool = load_adt_tool()
    module = adt_tool.load(ws, args.root_uuid)
    if args.display:
        os.environ['MACOS_DISPLAY'] = '1'   # read by run-macos-vm.py's make_adt (load() clears it)
    adt = output / 'kernel.macho.adt'
    adt_tool.make(module, args.fdt, adt, cpu_regs=None if args.cpu_regs == 'all' else args.cpu_regs, cpu_types=args.cpu_types)

    extra = list(args.kernel_arg)
    named = [a.removeprefix('drop:').split('=', 1)[0] for a in REQUIRED_ARGS + product['kernel_args'] + extra]
    if args.gpu_bundle and 'avf-gpu-ws' not in named:
        extra.append('avf-gpu-ws=2')   # WS2 by default with the GPU bundle (see the top)
    if args.gpu_bundle and 'avf-gpu-apps' not in named:
        extra.append('avf-gpu-apps=1')   # the apps' Metal device with the GPU bundle (see the top)
    if args.display and 'droidvm-display-hz' not in named:
        # DroidVMDisplay's refresh (its own default is 120). 60: CoreAnimation rounds each frame up to whole refresh slots, so at 30 a
        # window drew 29.5 fps (nextDrawable waited 21.7 ms a frame) and at 60 it drew 58.2 fps (gp56f/gp56h, avf-metal-probe -t w);
        # with the screen off the VM's CPU was the same (49% and 51% of a core, docs/reports/battery.md).
        extra.append('droidvm-display-hz=60')
    # drop:NAME removes NAME from our own arguments too (REQUIRED_ARGS, the product's, other --kernel-arg), not only from the
    # board's, which is all that run-macos-vm.py's kernel_args drops.
    dropped = {a.removeprefix('drop:') for a in extra if a.startswith('drop:')}
    if args.display and '-noprogress' not in extra:
        # The product's -noprogress hides the progress bar under the Apple logo, which a display boot shows as a Mac does (gp58:
        # the bar fills while the kernel and launchd start; the serial console is unchanged). --kernel-arg=-noprogress keeps it off.
        # -v (verbose text instead of the logo) is never ours: a caller that passes it gets the text and no bar.
        dropped.add('-noprogress')
    kept = [a for a in REQUIRED_ARGS + product['kernel_args'] + extra if a.startswith('drop:') or a.split('=', 1)[0] not in dropped]
    line = module.kernel_args(kept)
    trust = ws / f'artifacts/{product["tag"]}/boot/kernel.macho.trustcache'
    hashes = [h for bundle in args.gpu_bundle for f in sorted(bundle.resolve().rglob('*')) if f.is_file() and (h := cdhash(f))]
    if args.gpu_bundle:
        if not hashes:
            raise SystemExit(f'no signed Mach-O in {" ".join(map(str, args.gpu_bundle))}')
        own = output / 'kernel.macho.trustcache'
        own.write_bytes(owner_trust_bundle(hashes, trust.read_bytes()))
        print(f'{own}: {len(hashes)} CDHashes ' + ' '.join(h.hex() for h in hashes))
        trust = own
    seed = args.data_seed
    if seed is None:
        # The ADT asks for a packed ramdisk (PackedRAMDisk), and DarwinBoot refuses one that is not in its DBRDISK1 format
        # (PackedRamdisk.h: version 1, 4 KiB pages, logical size, extent count) with "Compromised Data". An empty 1 MiB disk: no extents.
        seed = output / 'placeholder-data.img'
        seed.write_bytes(b'DBRDISK1' + struct.pack('<IIQQ', 1, 4096, 1 << 20, 0))
    for path in (module.KERNEL, trust, seed, module.INPUTS / 'UniXNU.efi', module.INPUTS / 'DarwinBoot.efi'):
        if not Path(path).is_file():
            raise SystemExit(f'{path} is missing (avf/k27/build.sh)')
    local = output / 'disk'
    if local.exists():
        shutil.rmtree(local)
    local.mkdir()
    image = module.build_boot_disk(local, trust, seed, adt, line)
    final = output / 'boot.img'
    image.replace(final)
    local.rmdir()
    record = {'kernel': str(module.KERNEL), 'kernel_sha256': module.sha256(module.KERNEL), 'trustcache': str(trust), 'data_seed': str(seed),
              'fdt': str(args.fdt.resolve()), 'kernel_args': line, 'display': args.display,
              'trusted_cdhashes': [h.hex() for h in hashes], 'boot_img_sha256': module.sha256(final)}
    (output / 'boot.json').write_text(json.dumps(record, indent=1) + '\n')
    print(f'{final}: {record["boot_img_sha256"][:16]}\nkernel args: {line}')


if __name__ == '__main__':
    main()
