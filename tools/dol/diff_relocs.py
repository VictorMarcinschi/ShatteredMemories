#!/usr/bin/env python3
"""Check that matched functions of two DOLs differ only in address fields (relocations). Reads only.

    python -I tools/dol/diff_relocs.py <ref.dol> <ref r2> <ref r13> <tgt.dol> <tgt r2> <tgt r13> <pairs.txt> [names ...]

pairs.txt: "name ref_addr tgt_addr size" lines, or match_functions.py's log lines
("  name  ref 0x... -> 0x... size 0x..."). match_functions.py masks every load / store displacement,
so a masked match alone does not prove that struct offsets (OSContext / OSThread fields) are equal.
Here each differing word must be one of:
  - a branch (b / bl / bc) whose target is the same function-relative place or another matched pair
    (reported as "branch"),
  - an address half: lis rX,hi / addis rX,r0 and the addi / ori / load / store that uses rX after it
    (absolute address pair),
  - an access relative to r2 / r13 (small-data relocation).
Anything else (a displacement off a pointer register, an immediate that is not an address) is
reported as a real difference with its offset and both words.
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


def words(read, addr, size):
    return struct.unpack(f'>{size // 4}I', read(addr, size))


def classify(ws):
    """Per word: the set of registers that hold a lis-built address before this word."""
    hi_regs = set()
    tags = []
    for w in ws:
        op = w >> 26
        rd, ra = (w >> 21) & 31, (w >> 16) & 31
        tag = None
        if op == 15 and ra == 0:                    # lis rd, hi
            tag = 'lis'
            hi_regs.add(rd)
        elif op in (14, 24) and ((op == 14 and ra in hi_regs) or (op == 24 and rd in hi_regs)):
            tag = 'lo'                              # addi rd, rX, lo / ori rA, rS, lo
            dst = rd if op == 14 else ra
            hi_regs.add(dst)
        elif (32 <= op <= 55 or op in (56, 57, 60, 61)) and ra in hi_regs:
            tag = 'lo'
            if op < 36 or op in (40, 41, 42, 43, 48, 49, 50, 51):   # loads overwrite rd
                hi_regs.discard(rd)
        elif (32 <= op <= 55 or op in (14, 56, 57, 60, 61)) and ra in (2, 13):
            tag = 'sda'
            if op < 36 or op in (40, 41, 42, 43, 48, 49, 50, 51) or op == 14:
                hi_regs.discard(rd)
        elif op in (16, 18):
            tag = 'branch'
        else:
            # any other register write drops the register from the address set
            if op in (20, 21, 23, 24, 25, 26, 27, 28, 29):        # rlw*, ori/oris/xori/xoris, andi./andis. write rA
                hi_regs.discard(ra)
            elif op == 31:
                xo = (w >> 1) & 0x3FF
                rs_writes_ra = xo in (444, 28, 60, 124, 412, 476, 316, 284, 24, 536, 792, 824, 922, 954, 26)
                hi_regs.discard(ra if rs_writes_ra else rd)
            elif op in (7, 8, 10, 11, 12, 13, 14, 15):
                hi_regs.discard(rd)
        tags.append(tag)
    return tags


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('ref_dol'); ap.add_argument('ref_r2'); ap.add_argument('ref_r13')
    ap.add_argument('tgt_dol'); ap.add_argument('tgt_r2'); ap.add_argument('tgt_r13')
    ap.add_argument('pairs'); ap.add_argument('names', nargs='*')
    a = ap.parse_args()
    rref, rtgt = load_dol(a.ref_dol), load_dol(a.tgt_dol)
    pairs = []
    for l in open(a.pairs, encoding='utf-8', errors='replace'):
        m = re.match(r'\s*(\S+)\s+ref 0x([0-9A-F]{8}) -> 0x([0-9A-F]{8}) size 0x([0-9A-F]+)', l)
        m2 = re.match(r'\s*(\S+)\s+0x([0-9A-Fa-f]{8})\s+0x([0-9A-Fa-f]{8})\s+0x([0-9A-Fa-f]+)', l)
        m = m or m2
        if m:
            pairs.append((m.group(1), int(m.group(2), 16), int(m.group(3), 16), int(m.group(4), 16)))
    if a.names:
        want = set(a.names)
        pairs = [p for p in pairs if p[0] in want]
        missing = want - {p[0] for p in pairs}
        for n in sorted(missing):
            print(f'  NOT IN PAIRS {n}')
    bad_total = 0
    for n, ra, ta, size in pairs:
        wr, wt = words(rref, ra, size), words(rtgt, ta, size)
        tr, tt = classify(wr), classify(wt)
        counts = {'branch': 0, 'lis': 0, 'lo': 0, 'sda': 0}
        bad = []
        for i, (x, y) in enumerate(zip(wr, wt)):
            if x == y:
                continue
            t = tr[i] if tr[i] == tt[i] else None
            if t == 'branch':
                # same opcode / BO / BI / link bits; a relative target inside the function must stay
                if (x & 0xFC000003) != (y & 0xFC000003) if x >> 26 == 18 else (x & 0xFFFF0003) != (y & 0xFFFF0003):
                    t = None
                else:
                    if x >> 26 == 18:
                        d1 = ((x & 0x03FFFFFC) ^ 0x02000000) - 0x02000000
                        d2 = ((y & 0x03FFFFFC) ^ 0x02000000) - 0x02000000
                    else:
                        d1 = ((x & 0xFFFC) ^ 0x8000) - 0x8000
                        d2 = ((y & 0xFFFC) ^ 0x8000) - 0x8000
                    if 0 <= i * 4 + d1 < size or 0 <= i * 4 + d2 < size:
                        if d1 != d2:
                            t = None
            elif t in ('lis', 'lo', 'sda'):
                if (x & 0xFFFF0000) != (y & 0xFFFF0000):
                    t = None
            if t is None:
                bad.append((i * 4, x, y))
            else:
                counts[t] += 1
        bad_total += len(bad)
        summary = ', '.join(f'{k} {v}' for k, v in counts.items() if v)
        state = 'OK ' if not bad else 'DIFF'
        print(f'{state} {n:30} ref 0x{ra:08X} tgt 0x{ta:08X} size 0x{size:X}: '
              f'{"identical" if not summary and not bad else summary}{"" if not bad else f"; {len(bad)} other words differ"}')
        for off, x, y in bad[:12]:
            print(f'       +0x{off:03X}: {x:08X} -> {y:08X}')
    print(f'{len(pairs)} pairs, {bad_total} words differ outside address fields')
    return 1 if bad_total else 0


if __name__ == '__main__':
    sys.exit(main())
