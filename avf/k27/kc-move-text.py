#!/usr/bin/env python3
# SPDX-FileCopyrightText: 2026 DarwinDroid contributors
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Move the code of kept kexts out of the source-built kernel's way, before kc-build27.py builds the collection from kc27.

    kc-move-text.py KC27 KERNEL.macho OUTPUT [--keep BUNDLE_ID ...] [--native SPEC.json ...]

Same arguments as k27/kc-build27.py (the patched kc-build27.py runs this first and builds from OUTPUT). kc-build keeps each kext where
Apple's collection has it, and the k27 kernel's __TEXT_EXEC (k27/segaddrs.sh) is larger than Apple's: it starts lower, in the space of
kexts that no configuration kept so far. com.apple.filesystems.nfs, which mount_nfs loads (KextManagerLoadKextWithIdentifier), has its
code there (its __TEXT_EXEC ends inside the kernel's; com.apple.kext.triggers, which it links against, lies wholly inside), and so
have smbfs, webdav and tmpfs (k27/TODO.md, tmpfs). Keeping such a kext as it is would let the kernel's code overwrite its code.

This moves the __TEXT_EXEC of every kept kext that overlaps a segment of KERNEL to free space below the kernel's __TEXT_EXEC, inside the
collection's __TEXT_EXEC (the region kc-build gives its native kexts' code): the highest place not used by the kernel, by another kept
kext or by a kext a native stands in for. The move is a multiple of 16 KiB (the offset inside a page stays), and kexts that are
dropped anyway give up their segments there (zeroed, segment size 0, so kc-build's clearing of dropped kexts leaves the moved code
alone). What refers to the moved code is fixed up:
  * the moved code itself: b/bl, b.cond, cbz/cbnz, tbz/tbnz, adr, ldr (literal) and adrp whose target lies outside the moved range
    keep their target (re-encoded for the new pc); targets inside move with the code. An adrp on a page shared by moved and unmoved
    bytes is resolved through the add/ldr/str that completes it. A word that would need fixing but is not a branch to a symbol or a
    resolvable adrp stops the build (it may be data inside __text; corecrypto has such words, the filesystem kexts have none);
  * chained pointers (format 8) that target the moved range (function pointers in __DATA/__DATA_CONST, __auth_got of other kexts,
    kmod_info start/stop);
  * the kext's Mach-O header (segment vmaddr/fileoff, section addr/offset), its symbol values and its LC_FUNCTION_STARTS.
A kext whose other segments (__TEXT, __DATA, __DATA_CONST) overlap the kernel cannot be moved this way: that stops the build, as
does a jump table whose entries are relative to a table that stays (in __TEXT,__const). The tables of these kexts are the hardened
kind, in __text with entries relative to an adr in the code, so they move as they are.
Checked against the 27.2 vma2 collection: LLVM's disassembly of the moved code of nfs, smbfs, webdav and triggers reaches the same
targets as before (every other instruction unchanged), and kc-build27.py builds a collection from the result.
"""
import argparse
import json
import plistlib
import struct
import sys
from pathlib import Path

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE.parent / 'scripts'))   # installed as k27/kc-move-text.py in the macOS-DroidVM checkout (avf/k27/build.sh)
import fileset_kc  # noqa: E402

PAGE = 0x4000
ADRP_PAGE = 0x1000
NEW_BASE = 0xfffffff007004000         # kc-build.py's NEW_BASE: the kernel is linked at its final addresses from here
LC_SEGMENT_64, LC_SYMTAB, LC_FUNCTION_STARTS, LC_SEGMENT_SPLIT_INFO, LC_DATA_IN_CODE = 0x19, 0x2, 0x26, 0x1e, 0x29


def sext(value, bits):
    return value - (1 << bits) if value >> (bits - 1) & 1 else value


# PC-relative instructions: (name, mask, value, field low bit, field width, scale). adr/adrp are handled apart.
PCREL = (
    ('b/bl', 0x7c000000, 0x14000000, 0, 26, 4),
    ('b.cond', 0xff000000, 0x54000000, 5, 19, 4),
    ('cbz/cbnz', 0x7e000000, 0x34000000, 5, 19, 4),
    ('tbz/tbnz', 0x7e000000, 0x36000000, 5, 14, 4),
    ('ldr literal', 0x3b000000, 0x18000000, 5, 19, 4),
)


def decode(word, pc):
    """(kind, target) of a PC-relative instruction, (None, None) otherwise. An adrp's target is its page."""
    for name, mask, value, low, width, scale in PCREL:
        if word & mask == value:
            return name, pc + sext(word >> low & ((1 << width) - 1), width) * scale
    if word & 0x9f000000 == 0x10000000:
        return 'adr', pc + sext((word >> 5 & 0x7ffff) << 2 | word >> 29 & 3, 21)
    if word & 0x9f000000 == 0x90000000:
        return 'adrp', (pc & ~(ADRP_PAGE - 1)) + (sext((word >> 5 & 0x7ffff) << 2 | word >> 29 & 3, 21) << 12)
    return None, None


def encode(word, kind, pc, target):
    """WORD with its PC-relative field set so that it reaches TARGET from PC, or None if it cannot."""
    if kind == 'adrp':
        delta = (target >> 12) - (pc >> 12)
        if not -(1 << 20) <= delta < (1 << 20):
            return None
        return word & 0x9f00001f | (delta & 3) << 29 | (delta >> 2 & 0x7ffff) << 5
    delta = target - pc
    if kind == 'adr':
        if not -(1 << 20) <= delta < (1 << 20):
            return None
        return word & 0x9f00001f | (delta & 3) << 29 | (delta >> 2 & 0x7ffff) << 5
    name, mask, value, low, width, scale = next(p for p in PCREL if p[0] == kind)
    if delta % scale or not -(1 << (width - 1)) <= delta // scale < (1 << (width - 1)):
        return None
    field = ((1 << width) - 1) << low
    return word & ~field & 0xffffffff | (delta // scale & ((1 << width) - 1)) << low


def adrp_offset(words, index):
    """The low part an adrp at INDEX is completed with (add #imm, ldr/str [Xn, #imm], ldp/stp [Xn, #imm]) a few instructions later,
    or None when that is not clear (another write to the register, a branch, nothing within reach)."""
    rd = words[index] & 31
    for word in words[index + 1:index + 17]:
        rn = word >> 5 & 31
        if word & 0xffc00000 == 0x91000000 and rn == rd:                      # add Xd, Xn, #imm12
            return word >> 10 & 0xfff
        if word & 0x3b000000 == 0x39000000 and rn == rd:                      # ldr/str (unsigned offset)
            size, vector, opc = word >> 30, word >> 26 & 1, word >> 22 & 3
            scale = 4 if vector and opc & 2 else size
            return (word >> 10 & 0xfff) << scale
        if word & 0x3b800000 == 0x29000000 and rn == rd:                      # ldp/stp (signed offset)
            opc, vector = word >> 30, word >> 26 & 1
            scale = 2 + opc if vector else (3 if opc == 2 else 2)
            return sext(word >> 15 & 0x7f, 7) << scale
        if (word & 0x7c000000 == 0x14000000 or word & 0xfe000000 == 0xd6000000 or word & 0xff000000 == 0x54000000
                or word & 0x7e000000 in (0x34000000, 0x36000000)):
            return None                                                        # control flow before the pair completes
        if word & 31 == rd:
            return None                                                        # the register is written (or stored): not a plain pair
    return None


def jump_tables(words, base, size):
    """Jump tables whose entries would go stale: br xD after ldrsw xE, [xT, xI, lsl #2]; add xD, xB, xE where xB is still the table
    (entries relative to the table) and the table, from adrp/add xT, lies outside the moved code [BASE, BASE + SIZE). Tables whose
    entries are relative to an adr anchor in the code (xB redefined by adr between the load and the add; also the hardened x16/x17
    form, whose table sits in __text), or that lie in the moved code themselves, move with it."""
    found = []
    for index, word in enumerate(words):
        if word & 0xfffffc1f != 0xd61f0000:                                    # br xD
            continue
        rd, lo = word >> 5 & 31, max(0, index - 8)
        adds = [j for j in range(index - 1, lo - 1, -1) if words[j] & 0xffe0fc00 == 0x8b000000 and words[j] & 31 == rd]
        if not adds:
            continue
        add = adds[0]
        rb, re = words[add] >> 5 & 31, words[add] >> 16 & 31
        loads = [j for j in range(add - 1, lo - 1, -1) if words[j] & 0xffe0fc00 == 0xb8a07800 and words[j] & 31 == re]
        if not loads:
            continue
        load = loads[0]
        rt = words[load] >> 5 & 31
        between = [words[j] for j in range(load + 1, add) if words[j] & 31 == rb]
        if between and all(w & 0x9f000000 == 0x10000000 for w in between):
            continue                                                           # adr anchor: code-relative entries
        if rb != rt or between:
            found.append((base + index * 4, 'base register not followed'))
            continue
        page = add_imm = None
        for j in range(load - 1, max(-1, load - 9), -1):
            w = words[j]
            if add_imm is None and w & 0xffc00000 == 0x91000000 and w & 31 == rt and w >> 5 & 31 == rt:
                add_imm = w >> 10 & 0xfff
            elif w & 0x9f000000 == 0x90000000 and w & 31 == rt:
                page = decode(w, base + j * 4)[1]
                break
        table = None if page is None or add_imm is None else page + add_imm
        if table is None or not base <= table < base + size:
            found.append((base + index * 4, f'table {table:#x}' if table is not None else 'table not found'))
    return found


class Image:
    def __init__(self, data):
        self.kc = fileset_kc.Kernelcache(bytes(data))
        self.data = bytearray(data)
        self.base = self.kc.base

    def off(self, va):
        return va - self.base


def kernel_segments(path):
    data = Path(path).read_bytes()
    count, = struct.unpack_from('<I', data, 16)
    at, out = 32, []
    for _ in range(count):
        cmd, length = struct.unpack_from('<II', data, at)
        if cmd == LC_SEGMENT_64:
            name = data[at + 8:at + 24].split(b'\0')[0].decode()
            va, size = struct.unpack_from('<2Q', data, at + 24)
            if size and name not in ('__LINKEDIT', '__LINKINFO'):      # kc-build puts __LINKINFO in Apple's kernel's slot
                out.append((va - NEW_BASE, va - NEW_BASE + size, name))
        at += length
    return out


def kept_set(kc, keep, natives):
    """kc-build.py's choice: the dependency closure of --keep and the natives' libraries, without the kexts natives stand in for."""
    section = next(s for s in kc.segments if s['name'] == '__PRELINK_INFO')['sections'][0]
    blob = kc.data[section['fileoff']:section['fileoff'] + section['size']]
    info = plistlib.loads(blob.split(b'\0')[0])['_PrelinkInfoDictionary']
    roots = list(keep) + [lib for spec in natives for lib in spec['libraries']]
    stand_ins = {name for spec in natives if 'objects' in spec for name in spec.get('stands_in_for', [])}
    by_id = {e['CFBundleIdentifier']: e for e in info}
    found, todo = set(), list(roots)
    while todo:
        name = todo.pop()
        if name in found or name not in by_id or name in stand_ins:
            continue
        found.add(name)
        todo.extend(by_id[name].get('OSBundleLibraries', {}))
    return found & set(kc.entries), stand_ins & set(kc.entries)


def place(size, offset, low, high, occupied):
    """Highest start S in [LOW, HIGH - SIZE] with S = OFFSET (mod PAGE) whose range is clear of OCCUPIED [(start, end)]."""
    floor = lambda x: x - (x - offset) % PAGE   # noqa: E731
    start = floor(high - size)
    while start >= low:
        hits = [a for a, b, *_ in occupied if a < start + size and start < b]
        if not hits:
            return start
        start = floor(min(hits) - size)
    return None


def move(image, kernel, keep, natives, log=print):
    kc, data = image.kc, image.data
    kept, stand_ins = kept_set(kc, keep, natives)
    segs = {name: [s for s in kc.macho(name)['segments'] if s['size'] and s['name'] != '__LINKEDIT'] for name in kc.entries
            if name != 'com.apple.kernel'}

    # 1. What overlaps the kernel.
    moving, problems = [], []
    for name in sorted(kept):
        for seg in segs[name]:
            lo, hi = image.off(seg['va']), image.off(seg['va']) + seg['size']
            hits = [k for k in kernel if k[0] < hi and lo < k[1]]
            if not hits:
                continue
            if seg['name'] != '__TEXT_EXEC':
                problems.append(f'{name} {seg["name"]} {lo:#x}-{hi:#x} overlaps the kernel\'s {hits[0][2]}: only __TEXT_EXEC can be moved')
            else:
                moving.append((name, seg))
    if problems:
        raise SystemExit('kc-move-text: ' + '; '.join(problems))
    if not moving:
        log('kc-move-text: no kept kext overlaps the kernel, nothing to move')
        return {}

    # 2. Where to: the collection's __TEXT_EXEC below the kernel's, clear of the kernel, kept kexts and stood-in kexts.
    top_exec = next(s for s in kc.segments if s['name'] == '__TEXT_EXEC')
    low = image.off(top_exec['va'])
    high = min(k[0] for k in kernel if k[2] == '__TEXT_EXEC')
    occupied = [(a, b, n) for a, b, n in kernel]
    moving_ids = {(name, seg['va']) for name, seg in moving}
    for name in kept | stand_ins:
        for seg in segs[name]:
            if (name, seg['va']) not in moving_ids:
                occupied.append((image.off(seg['va']), image.off(seg['va']) + seg['size'], name))
    moves = {}                         # name -> (old start, size, delta)  (flat offsets)
    for name, seg in sorted(moving, key=lambda m: -m[1]['size']):
        old = image.off(seg['va'])
        new = place(seg['size'], old % PAGE, low, high, occupied)
        if new is None:
            raise SystemExit(f'kc-move-text: no room for {name} __TEXT_EXEC ({seg["size"]:#x} bytes) below the kernel\'s __TEXT_EXEC')
        occupied.append((new, new + seg['size'], name))
        moves[name] = (old, seg['size'], new - old)
    ranges = [(old, old + size, delta) for old, size, delta in moves.values()]

    def remap(flat):
        for a, b, delta in ranges:
            if a <= flat < b:
                return flat + delta
        return flat

    # 3. Dropped kexts give up what the moved code lands on.
    given = []
    for name in sorted(set(segs) - kept - stand_ins):
        for seg in segs[name]:
            lo, hi = image.off(seg['va']), image.off(seg['va']) + seg['size']
            if any(old + delta < hi and lo < old + delta + size for old, size, delta in moves.values()):
                given.append((name, seg))

    # 4. The moved code, re-encoded from the original words.
    symbols = {}                       # flat offsets of symbols of the kernel and the kept kexts (branch targets must be one)
    for name in kept | {'com.apple.kernel'}:
        for sym, kind, sect, desc, value in kc.symbols(kc.macho(name)):
            if value and not kind & 0xe0 and kind & 0x0e == 0x0e:
                symbols[image.off(value)] = sym
    new_text, counts = {}, {}
    for name, (old, size, delta) in moves.items():
        words = list(struct.unpack_from(f'<{size // 4}I', kc.data, old))
        changed = dict.fromkeys(('b/bl', 'b.cond', 'cbz/cbnz', 'tbz/tbnz', 'ldr literal', 'adr', 'adrp'), 0)
        bad = []
        for index, word in enumerate(words):
            pc = old + index * 4
            kind, target = decode(word, pc)
            if kind is None:
                continue
            if kind == 'adrp':
                page = target
                inside = [a < page + ADRP_PAGE and page < b for a, b, _ in ranges]
                whole = [a <= page and page + ADRP_PAGE <= b for a, b, _ in ranges]
                if any(inside) and not any(whole):     # a page that moved and unmoved bytes share: the pair says which
                    low_part = adrp_offset(words, index)
                    if low_part is None:
                        bad.append(f'adrp at {pc:#x} to a shared page {page:#x} without a clear add/ldr/str')
                        continue
                    full = page + low_part
                else:
                    full = page
                new_target = page + remap(full) - full
            else:
                new_target = remap(target)
            if new_target - target == delta:
                continue                               # moves with the code: the field stays
            if kind == 'b/bl' and target not in symbols:
                bad.append(f'{kind} at {pc:#x} to {target:#x}, not a symbol (data in __text?)')
                continue
            if kind not in ('b/bl', 'adrp'):
                bad.append(f'{kind} at {pc:#x} reaches out of the moved code to {target:#x}')
                continue
            word2 = encode(word, kind, pc + delta, new_target)
            if word2 is None:
                bad.append(f'{kind} at {pc:#x} cannot reach {new_target:#x} from {pc + delta:#x}')
                continue
            words[index] = word2
            changed[kind] += 1
        tables = jump_tables(words, image.base + old, size)
        if tables:
            bad.append(f'{len(tables)} jump tables relative to a table that stays, first at {tables[0][0]:#x} ({tables[0][1]})')
        if bad:
            raise SystemExit(f'kc-move-text: {name}: cannot move its __TEXT_EXEC: ' + '; '.join(bad[:8]) + (' ...' if len(bad) > 8 else ''))
        new_text[name] = words
        counts[name] = {k: v for k, v in changed.items() if v}

    # 5. Write: clear the old code and what the dropped kexts give up, then put the moved code in place.
    for old, size, delta in moves.values():
        data[old:old + size] = bytes(size)
    for name, seg in given:
        lo = image.off(seg['va'])
        data[lo:lo + seg['size']] = bytes(seg['size'])
        struct.pack_into('<Q', data, seg['command_offset'] + 32, 0)            # vmsize 0 and filesize 0 (fileoff stays): kc-build's
        struct.pack_into('<Q', data, seg['command_offset'] + 48, 0)            # clearing of dropped kexts skips the segment
    for name, (old, size, delta) in moves.items():
        struct.pack_into(f'<{size // 4}I', data, old + delta, *new_text[name])

    # 6. Chained pointers into the moved code.
    pointers = 0
    for site, value, target, *_ in kc.chained_sites():
        flat = image.off(target)
        new = remap(flat)
        if new != flat:
            if any(a <= image.off(site) < b for a, b, _ in ranges) or new >= 1 << 30:
                raise SystemExit(f'kc-move-text: pointer at {site:#x} cannot be moved')
            struct.pack_into('<Q', data, image.off(site), value & ~0x3fffffff | new)
            pointers += 1

    # 7. Headers, symbols and function starts of the moved kexts.
    for name, (old, size, delta) in moves.items():
        header = kc.entries[name]['fileoff']
        count, = struct.unpack_from('<I', data, header + 16)
        at, symtab, starts, text_va = header + 32, None, None, None
        for _ in range(count):
            cmd, length = struct.unpack_from('<II', data, at)
            if cmd == LC_SEGMENT_64:
                seg_name = bytes(data[at + 8:at + 24]).split(b'\0')[0].decode()
                vmaddr, vmsize, fileoff = struct.unpack_from('<3Q', data, at + 24)
                if seg_name == '__TEXT':
                    text_va = vmaddr
                if seg_name == '__TEXT_EXEC':
                    if fileoff != image.off(vmaddr):
                        raise SystemExit(f'kc-move-text: {name} __TEXT_EXEC fileoff {fileoff:#x} is not flat')
                    struct.pack_into('<Q', data, at + 24, vmaddr + delta)
                    struct.pack_into('<Q', data, at + 40, fileoff + delta)
                    for index in range(struct.unpack_from('<I', data, at + 64)[0]):
                        sat = at + 72 + index * 80
                        addr, = struct.unpack_from('<Q', data, sat + 32)
                        offset, = struct.unpack_from('<I', data, sat + 48)
                        struct.pack_into('<Q', data, sat + 32, addr + delta)
                        if offset:
                            struct.pack_into('<I', data, sat + 48, offset + delta)
            elif cmd == LC_SYMTAB:
                symtab = struct.unpack_from('<4I', data, at + 8)
            elif cmd == LC_FUNCTION_STARTS:
                starts = at
            elif cmd in (LC_SEGMENT_SPLIT_INFO, LC_DATA_IN_CODE):
                dataoff, datasize = struct.unpack_from('<II', data, at + 8)
                if datasize:
                    raise SystemExit(f'kc-move-text: {name} has load command {cmd:#x}, which this does not rewrite')
            at += length
        moved_symbols = 0
        if symtab:
            symoff, nsyms = symtab[:2]
            for index in range(nsyms):
                sat = symoff + index * 16
                kind, = struct.unpack_from('<B', data, sat + 4)
                value, = struct.unpack_from('<Q', data, sat + 8)
                if value and not kind & 0xe0 and kind & 0x0e == 0x0e and old <= image.off(value) < old + size:
                    struct.pack_into('<Q', data, sat + 8, value + delta)
                    moved_symbols += 1
        if starts is not None:
            rewrite_function_starts(data, starts, text_va, image, old, size, delta, name, log)
        log(f'kc-move-text: {name} __TEXT_EXEC {image.base + old:#x} -> {image.base + old + delta:#x} ({size:#x} bytes, '
            f'{delta // PAGE:+d} pages): fixed {counts[name] or "nothing"}, {moved_symbols} symbols')
    log(f'kc-move-text: {pointers} chained pointers retargeted; dropped kexts that gave up space: '
        + (', '.join(sorted({f'{n} {s["name"]}' for n, s in given})) or 'none'))
    gaps, at = [], low
    for a, b, _ in sorted(o for o in occupied if o[1] > low and o[0] < high) + [(high, high, None)]:
        if a > at:
            gaps.append(a - at)
        at = max(at, b)
    log(f'kc-move-text: free below the kernel\'s __TEXT_EXEC for native kexts: {sum(gaps):#x} bytes, largest gap {max(gaps, default=0):#x}')
    return moves


def uleb(data, at):
    value = shift = 0
    while True:
        byte = data[at]
        at += 1
        value |= (byte & 0x7f) << shift
        shift += 7
        if not byte & 0x80:
            return value, at


def uleb_bytes(value, length=0):
    out = bytearray()
    while True:
        byte = value & 0x7f
        value >>= 7
        out.append(byte | (0x80 if value or len(out) + 1 < length else 0))
        if not value and len(out) >= length:
            return bytes(out)


def rewrite_function_starts(data, command, text_va, image, old, size, delta, name, log):
    """LC_FUNCTION_STARTS lists functions as ULEB128 deltas from __TEXT: the first one changes, re-encoded in its old length."""
    dataoff, datasize = struct.unpack_from('<II', data, command + 8)
    if not datasize:
        return
    first, after = uleb(data, dataoff)
    flat = image.off(text_va + first)
    if not old <= flat < old + size:
        log(f'kc-move-text: {name}: its first function start {text_va + first:#x} is outside __TEXT_EXEC; function starts left as they are')
        return
    encoded = uleb_bytes(first + delta, after - dataoff)
    if len(encoded) != after - dataoff:
        struct.pack_into('<I', data, command + 12, 0)      # no room: drop the table (only backtraces and dtrace read it)
        log(f'kc-move-text: {name}: function starts dropped')
        return
    data[dataoff:after] = encoded


def check(before, after, moves, kernel):
    """Every PC-relative reference of the moved code reaches the same place as before (moved targets: moved with it)."""
    ranges = [(old, old + size, delta) for old, size, delta in moves.values()]

    def remap(flat):
        return next((flat + d for a, b, d in ranges if a <= flat < b), flat)

    for name, (old, size, delta) in moves.items():
        old_words = struct.unpack_from(f'<{size // 4}I', before.data, old)
        new_words = struct.unpack_from(f'<{size // 4}I', after.data, old + delta)
        for index, (w0, w1) in enumerate(zip(old_words, new_words)):
            k0, t0 = decode(w0, old + index * 4)
            k1, t1 = decode(w1, old + delta + index * 4)
            if k0 != k1 or (k0 is None and w0 != w1):
                raise SystemExit(f'check: {name} word {index} changed kind')
            if k0 and k0 != 'adrp' and t1 != remap(t0):
                raise SystemExit(f'check: {name} {k0} at {old + index * 4:#x}: {t1:#x}, expected {remap(t0):#x}')
            if k0 == 'adrp' and t1 - t0 not in (0, delta) + tuple(d for *_, d in ranges):
                raise SystemExit(f'check: {name} adrp at {old + index * 4:#x} moved its page by {t1 - t0:#x}')
    kc = after.kc
    old_sites = {site: target for site, value, target, *_ in before.kc.chained_sites()}
    new_sites = {site: target for site, value, target, *_ in kc.chained_sites()}
    if old_sites.keys() != new_sites.keys():
        raise SystemExit('check: the chained pointer sites changed')
    for site, target in old_sites.items():
        if new_sites[site] != after.base + remap(before.off(target)):
            raise SystemExit(f'check: pointer at {site:#x} targets {new_sites[site]:#x}, expected {after.base + remap(before.off(target)):#x}')
    for name in moves:
        for seg in kc.macho(name)['segments']:
            if seg['size'] and seg['name'] != '__LINKEDIT':
                lo, hi = after.off(seg['va']), after.off(seg['va']) + seg['size']
                hits = [k[2] for k in kernel if k[0] < hi and lo < k[1]]
                if hits:
                    raise SystemExit(f'check: {name} {seg["name"]} still overlaps the kernel {hits}')


def main(argv=None):
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument('kc')
    parser.add_argument('kernel')
    parser.add_argument('output')
    parser.add_argument('--keep', nargs='*', default=[])
    parser.add_argument('--native', nargs='*', default=[])
    args = parser.parse_args(argv)
    raw = Path(args.kc).read_bytes()
    before = Image(raw)
    image = Image(raw)
    kernel = kernel_segments(args.kernel)
    natives = [json.loads(Path(p).read_text()) for p in args.native]
    moves = move(image, kernel, args.keep, natives)
    if moves:
        check(before, Image(bytes(image.data)), moves, kernel)
    Path(args.output).write_bytes(image.data)
    print(f'kc-move-text: wrote {args.output}')


if __name__ == '__main__':
    main()
