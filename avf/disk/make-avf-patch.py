#!/usr/bin/env python3
# SPDX-FileCopyrightText: 2026 DarwinDroid contributors
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""The blocks in which NEW differs from BASE, as a patch for sparse-write -p (avf/disk/sparse-write.c) on the device:

    make-avf-patch.py BASE NEW PATCH.gz

BASE is the macOS disk the device holds as macos.img.base (avf/vm/run.sh disk), NEW a copy of it changed on the build host
(stage-avf-disk.py). Only the data regions of the two sparse files are read (SEEK_DATA), compared in 1 MiB chunks and, where a chunk
differs, in 4 KiB blocks. Format (gzip): "AVFPATCH", NEW's size (u64); then records of offset (u64), length (u32) and the bytes;
a record of length 0 ends it. All little endian.
"""
import argparse
import gzip
import os
import struct
from pathlib import Path

CHUNK = 1 << 20
BLOCK = 4096


def data_regions(fd, size):
    regions, offset = [], 0
    while offset < size:
        try:
            start = os.lseek(fd, offset, os.SEEK_DATA)
        except OSError:   # ENXIO: only a hole remains
            break
        end = os.lseek(fd, start, os.SEEK_HOLE)
        regions.append((start, end))
        offset = end
    return regions


def chunks(regions_a, regions_b, size):
    """Chunk-aligned offsets covering the data regions of either file, in order."""
    marks = sorted((s // CHUNK, -(-e // CHUNK)) for s, e in regions_a + regions_b)
    last = -1
    for first, end in marks:
        for index in range(max(first, last + 1), end):
            if index * CHUNK < size:
                yield index * CHUNK
            last = index


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument('base', type=Path)
    parser.add_argument('new', type=Path)
    parser.add_argument('patch', type=Path)
    args = parser.parse_args()
    base_fd, new_fd = os.open(args.base, os.O_RDONLY), os.open(args.new, os.O_RDONLY)
    base_size, size = os.fstat(base_fd).st_size, os.fstat(new_fd).st_size
    records = changed = 0
    with gzip.open(args.patch, 'wb', compresslevel=6) as out:
        out.write(b'AVFPATCH' + struct.pack('<Q', size))
        run_start, run = None, bytearray()

        def flush():
            nonlocal run_start, run, records, changed
            if run_start is not None:
                out.write(struct.pack('<QI', run_start, len(run)) + run)
                records += 1
                changed += len(run)
            run_start, run = None, bytearray()

        for offset in chunks(data_regions(base_fd, base_size), data_regions(new_fd, size), size):
            new = os.pread(new_fd, CHUNK, offset)
            old = os.pread(base_fd, CHUNK, offset).ljust(len(new), b'\0')
            if new == old:
                flush()
                continue
            for at in range(0, len(new), BLOCK):
                if new[at:at + BLOCK] == old[at:at + BLOCK]:
                    flush()
                    continue
                if run_start is None or run_start + len(run) != offset + at:
                    flush()
                    run_start = offset + at
                run += new[at:at + BLOCK]
        flush()
        out.write(struct.pack('<QI', 0, 0))
    print(f'{args.patch}: {records} runs, {changed >> 10} KiB changed, {args.patch.stat().st_size >> 10} KiB')


if __name__ == '__main__':
    main()
