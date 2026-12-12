#!/usr/bin/env python3
# SPDX-FileCopyrightText: 2026 DarwinDroid contributors
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Replace the linker's signature of a Mach-O file with an ad hoc one that carries entitlements, in place:

    sign-entitlements.py [--identifier ID] [--bundle] ENTITLEMENTS.plist BINARY

Why: CoreMediaIO takes a camera extension that did not come through the system extension daemon only when its signature has the
com.apple.private.cmio.extension.configuration entitlement (avf/docs/reports/camera.md). The WSL build's linker (scripts/apple-ld.py)
signs without entitlements and has no way to add them. The kernel honours any entitlement of a file whose CDHash is in the boot's
trust cache (make-avf-boot.py --gpu-bundle), so an ad hoc signature is enough; nothing here needs a certificate.

The file must be a thin 64-bit Mach-O with a signature at the end of __LINKEDIT, which is what the linker writes. The new signature
has one SHA-256 code directory (4 KiB pages), an empty requirement set, and the entitlements twice, as the plist and in DER: the
kernel wants the DER form, the Security framework reads either. Run it before make-avf-boot.py: the CDHash changes.

--bundle is for BINARY = X/Contents/MacOS/NAME, the main executable of a bundle that holds nothing but it and Contents/Info.plist:
the signature then seals Info.plist and an empty resource list (written to Contents/_CodeSignature/CodeResources), as codesign's does
for such a bundle, so that the Security framework finds the bundle whole when it is asked about the running process.

Formats, written here from public sources only: XNU osfmk/kern/cs_blobs.h (the CSMAGIC_* and CSSLOT_* constants, the SuperBlob,
BlobIndex and CodeDirectory layouts, the CS_* flags) and <mach-o/loader.h>. The DER form (an APPLICATION 16 holding the version 1 and
a CONTEXT 16 of key and value pairs, keys in byte order) was checked against what codesign writes for the same plist
(test/run-host-test.sh does that again on every run).
"""
import argparse
import hashlib
import plistlib
import struct
from pathlib import Path

MH_MAGIC_64, MH_EXECUTE = 0xfeedfacf, 2
LC_SEGMENT_64, LC_CODE_SIGNATURE = 0x19, 0x1d
CSMAGIC_EMBEDDED_SIGNATURE, CSMAGIC_CODEDIRECTORY, CSMAGIC_REQUIREMENTS = 0xfade0cc0, 0xfade0c02, 0xfade0c01
CSMAGIC_EMBEDDED_ENTITLEMENTS, CSMAGIC_EMBEDDED_DER_ENTITLEMENTS = 0xfade7171, 0xfade7172
CSSLOT_CODEDIRECTORY, CSSLOT_INFOSLOT, CSSLOT_REQUIREMENTS, CSSLOT_RESOURCEDIR = 0, 1, 2, 3
CSSLOT_ENTITLEMENTS, CSSLOT_DER_ENTITLEMENTS = 5, 7
CS_ADHOC, CS_HASHTYPE_SHA256, CS_EXECSEG_MAIN_BINARY = 0x2, 2, 0x1
CD_VERSION, CD_HEADER = 0x20400, 88   # the version with the executable segment's fields
PAGE_SHIFT = 12
VM_PAGE = 0x4000


def der(tag, body):
    n = len(body)
    if n < 0x80:
        return bytes([tag, n]) + body
    length = n.to_bytes((n.bit_length() + 7) // 8, 'big')
    return bytes([tag, 0x80 | len(length)]) + length + body


def der_value(value):
    if isinstance(value, bool):
        return der(0x01, b'\xff' if value else b'\x00')
    if isinstance(value, int):
        return der(0x02, value.to_bytes(value.bit_length() // 8 + 1, 'big', signed=True))
    if isinstance(value, str):
        return der(0x0c, value.encode())
    if isinstance(value, list):
        return der(0x30, b''.join(der_value(v) for v in value))
    raise SystemExit(f'entitlement value of type {type(value).__name__}: only booleans, integers, strings and arrays')


def der_entitlements(entitlements):
    pairs = b''.join(der(0x30, der(0x0c, key.encode()) + der_value(entitlements[key]))
                     for key in sorted(entitlements, key=lambda k: k.encode()))
    return der(0x70, der(0x02, b'\x01') + der(0xb0, pairs))


def blob(magic, body):
    return struct.pack('>II', magic, 8 + len(body)) + body


def sign(data, identifier, entitlements_xml, sealed):
    """The file's bytes with the new signature and its CDHash. sealed: {special slot: the bytes of the file it seals}."""
    if len(data) < 32 or struct.unpack_from('<I', data)[0] != MH_MAGIC_64:
        raise SystemExit('not a thin 64-bit Mach-O file')
    filetype, ncmds = struct.unpack_from('<II', data, 12)
    at, text, linkedit, signature = 32, None, None, None
    for _ in range(ncmds):
        cmd, size = struct.unpack_from('<II', data, at)
        if cmd == LC_SEGMENT_64:
            name = data[at + 8:at + 24].rstrip(b'\0')
            fileoff, filesize = struct.unpack_from('<QQ', data, at + 40)
            if name == b'__TEXT':
                text = (fileoff, filesize)
            if name == b'__LINKEDIT':
                linkedit = (at, fileoff)
        if cmd == LC_CODE_SIGNATURE:
            signature = (at, *struct.unpack_from('<II', data, at + 8))
        at += size
    if not text or not linkedit or not signature:
        raise SystemExit('no __TEXT, __LINKEDIT or signature: link with scripts/apple-ld.py first')
    command, code_limit, old_size = signature
    if code_limit + old_size != len(data):
        raise SystemExit('the signature is not at the end of the file')

    entitlements = plistlib.loads(entitlements_xml)
    parts = {
        CSSLOT_REQUIREMENTS: blob(CSMAGIC_REQUIREMENTS, struct.pack('>I', 0)),
        CSSLOT_ENTITLEMENTS: blob(CSMAGIC_EMBEDDED_ENTITLEMENTS, entitlements_xml),
        CSSLOT_DER_ENTITLEMENTS: blob(CSMAGIC_EMBEDDED_DER_ENTITLEMENTS, der_entitlements(entitlements)),
    }
    special = {slot: hashlib.sha256(part).digest() for slot, part in parts.items()}
    special.update({slot: hashlib.sha256(content).digest() for slot, content in sealed.items()})
    slots, pages = max(special), (code_limit + (1 << PAGE_SHIFT) - 1) >> PAGE_SHIFT
    name = identifier.encode() + b'\0'
    directory_size = CD_HEADER + len(name) + 32 * (slots + pages)
    total = 12 + 8 * (1 + len(parts)) + directory_size + sum(len(p) for p in parts.values())
    padded = (total + 15) & ~15

    # The load commands are inside the first page, so they change before anything is hashed.
    code = bytearray(data[:code_limit])
    struct.pack_into('<II', code, command + 8, code_limit, padded)
    segment, fileoff = linkedit
    filesize = code_limit + padded - fileoff
    struct.pack_into('<Q', code, segment + 32, (filesize + VM_PAGE - 1) & ~(VM_PAGE - 1))   # vmsize
    struct.pack_into('<Q', code, segment + 48, filesize)

    hashes = b''.join(special.get(slot, bytes(32)) for slot in range(slots, 0, -1))
    hashes += b''.join(hashlib.sha256(code[i << PAGE_SHIFT:(i + 1) << PAGE_SHIFT]).digest() for i in range(pages))
    directory = struct.pack('>IIIIIIIIIBBBBIIIIQQQQ', CSMAGIC_CODEDIRECTORY, directory_size, CD_VERSION, CS_ADHOC,
                            CD_HEADER + len(name) + 32 * slots, CD_HEADER, slots, pages, code_limit, 32, CS_HASHTYPE_SHA256, 0,
                            PAGE_SHIFT, 0, 0, 0, 0, 0, text[0], text[1], CS_EXECSEG_MAIN_BINARY if filetype == MH_EXECUTE else 0)
    directory += name + hashes
    assert len(directory) == directory_size

    ordered = [(CSSLOT_CODEDIRECTORY, directory)] + sorted(parts.items())
    index, body, offset = b'', b'', 12 + 8 * len(ordered)
    for slot, part in ordered:
        index += struct.pack('>II', slot, offset)
        body += part
        offset += len(part)
    superblob = struct.pack('>III', CSMAGIC_EMBEDDED_SIGNATURE, offset, len(ordered)) + index + body
    assert len(superblob) == total
    return bytes(code) + superblob + bytes(padded - total), hashlib.sha256(directory).digest()[:20]


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument('--identifier', help='the signing identifier (default: the file name)')
    parser.add_argument('--bundle', action='store_true', help="seal the bundle's Info.plist and an empty resource list too")
    parser.add_argument('entitlements', type=Path)
    parser.add_argument('binary', type=Path)
    args = parser.parse_args()
    sealed = {}
    if args.bundle:
        contents = args.binary.resolve().parent.parent
        seal = contents / '_CodeSignature/CodeResources'
        others = sorted(str(f.relative_to(contents)) for f in contents.rglob('*')
                        if f.is_file() and f not in (contents / 'Info.plist', args.binary.resolve(), seal))
        if args.binary.resolve().parent.name != 'MacOS' or not (contents / 'Info.plist').is_file() or others:
            raise SystemExit(f'--bundle: {contents} must hold Info.plist and MacOS/{args.binary.name} only (also there: {others})')
        # No file is sealed, and the rules say that any file found later is one that should have been.
        resources = plistlib.dumps({'files': {}, 'files2': {}, 'rules': {'^.*': True},
                                    'rules2': {'^.*': True, '^Info\\.plist$': {'omit': True, 'weight': 20.0}}})
        seal.parent.mkdir(exist_ok=True)
        seal.write_bytes(resources)
        sealed = {CSSLOT_INFOSLOT: (contents / 'Info.plist').read_bytes(), CSSLOT_RESOURCEDIR: resources}
    signed, cdhash = sign(args.binary.read_bytes(), args.identifier or args.binary.name, args.entitlements.read_bytes(), sealed)
    args.binary.write_bytes(signed)
    print(f'{args.binary.name}: ad hoc signature with entitlements, CDHash {cdhash.hex()}')


if __name__ == '__main__':
    main()
