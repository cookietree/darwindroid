#!/usr/bin/env python3
# SPDX-FileCopyrightText: 2026 DarwinDroid contributors
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Wraps our own AIR bitcode (shaders/dd-probe.ll, one module per function by metal/split-ll.py, through llvm-as) in a thin metallib,
the container -[MTLDevice newLibraryWithData:] takes, for avf-metal-probe (phase 1b of avf/docs/reports/gpu-app-renderer.md). No Apple
tool or byte goes in: the container is written here from its documented layout, around bitcode built from our source.

    metallib.py OUT.metallib --air-version 2.6 --language-version 3.1 NAME:STAGE:FILE.air [NAME:STAGE:FILE.air ...]

STAGE is vertex, fragment or kernel. FILE is that function's own module, declaring only that entry point (with its callees): an
executable library keeps one module per function, and metal2vulkan refuses a function whose module declares more entries or
overlaps another's. The layout:

  header (0x58 bytes): "MTLB", platform u16 0x8001 (macOS, 64-bit), container version u16 2.9, file type u8 0 (executable), OS u8
    0x81 (macOS), OS version u16 14.0, then u64 file size and (offset, size) of the function list, the public metadata, the private
    metadata and the bitcode
  function list: u32 count, then per function u32 entry size (counting itself) and tags NAME (C string), TYPE (u8 stage), HASH
    (SHA-256 of its bitcode), MDSZ (u64 bitcode size), OFFT (u64 offsets into the public, private and bitcode sections), VERS (u16 AIR
    major, minor, language major, minor), ENDT; then the extended tag list, empty (ENDT)
  public and private metadata: per function u32 size and an empty tag list (ENDT)
  bitcode: each function's module in LLVM's bitcode wrapper (magic 0x0B17C0DE, as Apple's AIR toolchain stores it)
A tag is a fourcc and a u16 length; integers are little endian.
"""
import argparse
import hashlib
import struct
import sys
from pathlib import Path

STAGES = {'vertex': 0, 'fragment': 1, 'kernel': 2}
HEADER = 0x58


def wrapped(bitcode):
    if bitcode[:4] == b'\xde\xc0\x17\x0b':
        return bitcode
    if bitcode[:4] != b'BC\xc0\xde':
        sys.exit('metallib: the input is not LLVM bitcode')
    # magic, version 0, offset of the stream, its size, CPU type (none)
    return struct.pack('<IIIII', 0x0B17C0DE, 0, 20, len(bitcode), 0xFFFFFFFF) + bitcode


def tag(fourcc, payload=b''):
    return fourcc + struct.pack('<H', len(payload)) + payload


def version(text):
    major, minor = text.split('.')
    return int(major), int(minor)


def main():
    a = argparse.ArgumentParser(description=__doc__.split('\n')[0])
    a.add_argument('out', type=Path)
    a.add_argument('--air-version', type=version, required=True)
    a.add_argument('--language-version', type=version, required=True)
    a.add_argument('functions', nargs='+', metavar='NAME:STAGE:FILE')
    args = a.parse_args()
    functions = []
    for item in args.functions:
        name, stage, file = (item.split(':', 2) + ['', ''])[:3]
        if stage not in STAGES or not name or not file:
            sys.exit(f'metallib: {item}: want NAME:vertex:FILE, NAME:fragment:FILE or NAME:kernel:FILE')
        functions.append((name, STAGES[stage], wrapped(Path(file).read_bytes())))

    empty_record = struct.pack('<I', 4) + b'ENDT'   # a metadata record: its size, then an empty tag list
    entries, public, private, bitcode = [], b'', b'', b''
    for name, stage, module in functions:
        offsets = struct.pack('<QQQ', len(public), len(private), len(bitcode))
        public += empty_record
        private += empty_record
        bitcode += module
        tags = (tag(b'NAME', name.encode() + b'\0') + tag(b'TYPE', bytes([stage])) + tag(b'HASH', hashlib.sha256(module).digest())
                + tag(b'MDSZ', struct.pack('<Q', len(module))) + tag(b'OFFT', offsets)
                + tag(b'VERS', struct.pack('<HHHH', *args.air_version, *args.language_version)) + b'ENDT')
        entries.append(struct.pack('<I', 4 + len(tags)) + tags)
    listing = b''.join(entries)
    extended = b'ENDT'
    list_at = HEADER
    public_at = list_at + 4 + len(listing) + len(extended)
    private_at = public_at + len(public)
    bitcode_at = private_at + len(private)
    size = bitcode_at + len(bitcode)
    header = b'MTLB' + struct.pack('<HHHBBHH', 0x8001, 2, 9, 0, 0x81, 14, 0) + struct.pack(
        '<9Q', size, list_at, len(listing), public_at, len(public), private_at, len(private), bitcode_at, len(bitcode))
    assert len(header) == HEADER
    data = header + struct.pack('<I', len(functions)) + listing + extended + public + private + bitcode
    assert len(data) == size
    args.out.write_bytes(data)
    print(f'metallib: {len(functions)} functions, {size} bytes -> {args.out.name}')


if __name__ == '__main__':
    main()
