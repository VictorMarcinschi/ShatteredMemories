#!/usr/bin/env python3
"""Find functions of a reference DOL (with known names and sizes) inside another DOL by byte
pattern, with address-bearing instruction fields masked. Reads only.

    python -I tools/dol/match_functions.py <ref.dol> <ref symbols.txt> <ref names.txt> <target.dol> <target symbols.txt> [--out names.txt]

ref names.txt: lines "name 0x8XXXXXXX" (the recompiler's symbols.txt format, `name = 0x...` also
accepted). For each named reference function, the function bytes (size from the reference dtk
symbols.txt) are masked: branch displacements (b / bc), the immediates of lis / addi / addis / ori
and the displacement of loads / stores stay as opcode + registers only. The same mask is applied
to every dtk function of the target with the same size, and a unique match is reported.
Functions that match more than one target function are reported as ambiguous. With --by-order an
ambiguous function is settled by link order: SDK libraries keep their object order, so the one hit
that lies between the targets of the nearest uniquely matched reference functions before and after it,
at the same distance from the one before, is taken (reported as "by order").
"""
import argparse
import re
import struct
import sys


def load_dol(path):
    b = open(path, 'rb').read()
    h = struct.unpack('>18I18I18I', b[:0xD8])
    secs = [(h[18 + i], h[i], h[36 + i]) for i in range(18) if h[36 + i]]
    def read(addr, n):
        for a, o, s in secs:
            if a <= addr < a + s:
                return b[o + addr - a:o + addr - a + n]
        return None
    return read


def dtk_functions(path):
    out = {}
    for l in open(path, encoding='utf-8', errors='replace'):
        m = re.match(r'(\S+) = (\S+):0x([0-9A-F]+); // type:function size:0x([0-9A-F]+)', l)
        if m:
            out[int(m.group(3), 16)] = (m.group(1), int(m.group(4), 16))
    return out


def mask(words):
    out = []
    for w in words:
        op = w >> 26
        if op in (18, 16):          # b, bc: keep opcode, BO/BI, AA/LK; drop displacement
            w &= 0xFC000003 if op == 18 else 0xFFFF0003
        elif op in (14, 15, 24, 25, 28, 29, 10, 11, 7, 8, 12, 13):  # addi addis ori oris andi andis cmpli cmpi mulli subfic addic addic.
            w &= 0xFFFF0000
        elif 32 <= op <= 55 or op in (58, 62):   # loads / stores with displacement (incl. psq_l/st 56,57,60,61)
            w &= 0xFFFF0000
        elif op in (56, 57, 60, 61):
            w &= 0xFFFFF000
        out.append(w)
    return tuple(out)


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('ref_dol'); ap.add_argument('ref_syms'); ap.add_argument('ref_names')
    ap.add_argument('tgt_dol'); ap.add_argument('tgt_syms'); ap.add_argument('--out')
    ap.add_argument('--by-order', action='store_true')
    a = ap.parse_args()
    rref, rtgt = load_dol(a.ref_dol), load_dol(a.tgt_dol)
    fref, ftgt = dtk_functions(a.ref_syms), dtk_functions(a.tgt_syms)
    names = []
    for l in open(a.ref_names, encoding='utf-8', errors='replace'):
        m = re.match(r'\s*(\w+)\s*=?\s*0x([0-9A-Fa-f]{8})', l)
        m2 = re.match(r'\s*dol:0x([0-9A-Fa-f]{8})\s+0x[0-9A-Fa-f]+\s+(\w+)', l)   # names_<title>.txt format
        if m:
            names.append((m.group(1), int(m.group(2), 16)))
        elif m2:
            names.append((m2.group(2), int(m2.group(1), 16)))
    # index target functions by (size, masked bytes)
    by_size = {}
    for addr, (n, size) in ftgt.items():
        if size == 0 or size > 0x4000:
            continue
        b = rtgt(addr, size)
        if b is None or len(b) < size:
            continue
        key = mask(struct.unpack(f'>{size // 4}I', b[:size & ~3]))
        by_size.setdefault(key, []).append(addr)
    found, same_addr, ambiguous, missing = [], 0, [], []
    for n, addr in names:
        if addr not in fref:
            missing.append((n, addr, 'not a dtk function in the reference'))
            continue
        size = fref[addr][1]
        b = rref(addr, size)
        key = mask(struct.unpack(f'>{size // 4}I', b[:size & ~3]))
        hits = by_size.get(key, [])
        if len(hits) == 1:
            exact = rtgt(hits[0], size) == b
            found.append((n, addr, hits[0], size, exact))
            same_addr += hits[0] == addr
        elif hits:
            ambiguous.append((n, addr, hits))
        else:
            missing.append((n, addr, f'no target function with the same masked bytes (size 0x{size:X})'))
    by_order = 0
    if a.by_order and found:
        anchors = sorted((ra, ta) for n, ra, ta, size, exact in found)
        still = []
        for n, ra, hits in ambiguous:
            before = [x for x in anchors if x[0] < ra]
            after = [x for x in anchors if x[0] > ra]
            pick = None
            if before and after:
                lo, hi = before[-1], after[0]
                inside = [h for h in hits if lo[1] < h < hi[1]]
                same = [h for h in inside if h - lo[1] == ra - lo[0]]
                pick = same[0] if len(same) == 1 else (inside[0] if len(inside) == 1 else None)
            if pick is None:
                still.append((n, ra, hits))
            else:
                size = fref[ra][1]
                found.append((n, ra, pick, size, rtgt(pick, size) == rref(ra, size)))
                by_order += 1
        ambiguous = still
    print(f'{len(names)} names: {len(found)} unique matches ({by_order} by order) ({sum(1 for f in found if f[4])} byte-identical), '
          f'{len(ambiguous)} ambiguous, {len(missing)} missing')
    for n, ra, ta, size, exact in found:
        print(f'  {n:32} ref 0x{ra:08X} -> 0x{ta:08X} size 0x{size:X}{"" if exact else " (relocs differ)"}')
    for n, ra, hits in ambiguous:
        print(f'  AMBIGUOUS {n:22} ref 0x{ra:08X} -> {", ".join(f"0x{h:08X}" for h in hits[:6])}')
    for n, ra, why in missing:
        print(f'  MISSING   {n:22} ref 0x{ra:08X}: {why}')
    if a.out:
        with open(a.out, 'w', encoding='utf-8') as f:
            for n, ra, ta, size, exact in found:
                f.write(f'{n} = 0x{ta:08X}\n')
    return 0


if __name__ == '__main__':
    sys.exit(main())
