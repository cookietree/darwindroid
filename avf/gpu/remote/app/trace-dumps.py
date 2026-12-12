#!/usr/bin/env python3
# SPDX-FileCopyrightText: 2026 DarwinDroid contributors
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""The trace's dumps (ddgpu.c, WS2 part 3) as PNG files, next to them or in another directory.

The app writes each render target it dumps as raw texels, rows packed, named cbC-eE-WHAT-tT-WxH-fF.raw (F the MTLPixelFormat).
This writes cbC-eE-WHAT-tT-WxH-fF.png for the formats it knows: 8-bit RGBA and BGRA (70, 71, 80, 81) as RGBA, RGBA16Float (115)
clamped to [0, 1], R8 (10) as grey; others are listed and left. Python 3 only, no other module.

    python3 trace-dumps.py DUMPS_DIR [OUT_DIR]
"""
import os
import re
import struct
import sys
import zlib

NAME = re.compile(r'^cb(\d+)-e(\d+)-(\w+)-t(\d+)-(\d+)x(\d+)-f(\d+)\.raw$')


def png(path, width, height, rows, colour):
    """rows: the picture's bytes, rows packed; colour: 6 RGBA or 0 grey (8 bits)."""
    channels = 4 if colour == 6 else 1
    stride = width * channels
    body = b''.join(b'\0' + rows[y * stride:(y + 1) * stride] for y in range(height))

    def chunk(kind, data):
        return struct.pack('>I', len(data)) + kind + data + struct.pack('>I', zlib.crc32(kind + data) & 0xffffffff)

    with open(path, 'wb') as f:
        f.write(b'\x89PNG\r\n\x1a\n')
        f.write(chunk(b'IHDR', struct.pack('>IIBBBBB', width, height, 8, colour, 0, 0, 0)))
        f.write(chunk(b'IDAT', zlib.compress(body, 6)))
        f.write(chunk(b'IEND', b''))


def convert(raw, width, height, fmt):
    """(bytes, colour) for png(), or None for a format this does not know."""
    n = width * height
    if fmt in (70, 71) and len(raw) == n * 4:
        return bytes(raw), 6
    if fmt in (80, 81) and len(raw) == n * 4:
        out = bytearray(raw)
        out[0::4], out[2::4] = raw[2::4], raw[0::4]
        return bytes(out), 6
    if fmt == 10 and len(raw) == n:
        return bytes(raw), 0
    if fmt == 115 and len(raw) == n * 8:
        halves = (v for (v,) in struct.iter_unpack('<e', raw))   # array's 'e' typecode is newer than some Pythons
        return bytes(max(0, min(255, int(v * 255 + 0.5))) if v == v else 0 for v in halves), 6
    return None


def main():
    if len(sys.argv) < 2:
        sys.exit(__doc__)
    source = sys.argv[1]
    target = sys.argv[2] if len(sys.argv) > 2 else source
    os.makedirs(target, exist_ok=True)
    done = left = 0
    for name in sorted(os.listdir(source)):
        m = NAME.match(name)
        if not m:
            continue
        width, height, fmt = int(m.group(5)), int(m.group(6)), int(m.group(7))
        with open(os.path.join(source, name), 'rb') as f:
            raw = f.read()
        picture = convert(raw, width, height, fmt)
        if not picture:
            print(f'trace-dumps: {name}: format {fmt} ({len(raw)} bytes) left as it is')
            left += 1
            continue
        png(os.path.join(target, name[:-4] + '.png'), width, height, *picture)
        done += 1
    print(f'trace-dumps: {done} PNG files in {target}, {left} dumps left raw')


if __name__ == '__main__':
    main()
