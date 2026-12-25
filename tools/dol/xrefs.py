#!/usr/bin/env python3
"""Find code references to addresses (or to strings) in a DOL without a disassembler project.
Reads only.

    python -I tools/dol/xrefs.py <dol> --r2 0x.. --r13 0x.. [--symbols dtk symbols.txt] (<addr> | "<string>") ...

Finds: lis rX, hi + addi/ori/load/store rY, lo(rX) pairs (the pair may be separated by other
instructions that do not write rX), and d(r2) / d(r13) small-data references. For a quoted string
argument, every occurrence of the string (NUL-terminated) in the DOL's data is looked up first.
Also reports data words holding the address (pointer tables). With --symbols, the containing dtk
function is named.
"""
import argparse
import re
import struct
import sys


def load_dol(path):
    b = open(path, 'rb').read()
    h = struct.unpack('>18I18I18I', b[:0xD8])
    secs = [(h[18 + i], h[i], h[36 + i], i < 7) for i in range(18) if h[36 + i]]
    return b, secs


def s16(v):
    return v - 0x10000 if v & 0x8000 else v


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('dol')
    ap.add_argument('targets', nargs='+')
    ap.add_argument('--r2', default='0')
    ap.add_argument('--r13', default='0')
    ap.add_argument('--symbols')
    a = ap.parse_args()
    b, secs = load_dol(a.dol)
    r2, r13 = int(a.r2, 16), int(a.r13, 16)
    fns = []
    if a.symbols:
        for l in open(a.symbols, encoding='utf-8', errors='replace'):
            m = re.match(r'(\S+) = (\S+):0x([0-9A-F]+); // type:function size:0x([0-9A-F]+)', l)
            if m:
                fns.append((int(m.group(3), 16), int(m.group(4), 16), m.group(1)))
        fns.sort()

    def fn_of(addr):
        lo, hi = 0, len(fns)
        while lo < hi:
            mid = (lo + hi) // 2
            if fns[mid][0] <= addr:
                lo = mid + 1
            else:
                hi = mid
        if lo and fns[lo - 1][0] <= addr < fns[lo - 1][0] + fns[lo - 1][1]:
            f = fns[lo - 1]
            return f'{f[2]}+0x{addr - f[0]:X}'
        return '?'

    targets = []
    for t in a.targets:
        if re.fullmatch(r'0x[0-9A-Fa-f]+', t):
            targets.append((int(t, 16), t))
        else:
            pat = t.encode('latin-1')
            for addr, off, size, _ in secs:
                d = b[off:off + size]
                i = d.find(pat)
                while i >= 0:
                    # the string may sit inside a longer one: report the start of the C string
                    s = i
                    while s > 0 and d[s - 1] != 0:
                        s -= 1
                    targets.append((addr + s, repr(t) + ('' if s == i else f' (inside string at +0x{i - s:X})')))
                    i = d.find(pat, i + len(pat))
    for tgt, label in targets:
        print(f'== 0x{tgt:08X} {label}')
        # pointers in data
        pat = struct.pack('>I', tgt)
        for addr, off, size, is_text in secs:
            d = b[off:off + size]
            i = d.find(pat)
            while i >= 0:
                if (i & 3) == 0:
                    print(f'   data word at 0x{addr + i:08X}' + ('' if not is_text else f' (in code, {fn_of(addr + i)})'))
                i = d.find(pat, i + 1)
        # code references
        for addr, off, size, is_text in secs:
            if not is_text:
                continue
            words = struct.unpack(f'>{size // 4}I', b[off:off + (size & ~3)])
            hi = {}
            for i, w in enumerate(words):
                op, rd, ra, imm = w >> 26, (w >> 21) & 31, (w >> 16) & 31, w & 0xFFFF
                pc = addr + 4 * i
                if op == 15 and ra == 0:
                    hi[rd] = imm << 16
                    continue
                val = None
                if op == 14 and ra in hi:
                    val = (hi[ra] + s16(imm)) & 0xFFFFFFFF
                elif op == 24 and ra in hi:
                    val = hi[ra] | imm
                elif (32 <= op <= 55 or op in (58, 62)) and ra in hi:
                    val = (hi[ra] + s16(imm)) & 0xFFFFFFFF
                if val == tgt:
                    print(f'   code 0x{pc:08X} ({fn_of(pc)}) abs pair, op {op}')
                if op in (14, 24) or 32 <= op <= 55 or op in (58, 62):
                    if ra == 13 and r13 and (r13 + s16(imm)) & 0xFFFFFFFF == tgt:
                        print(f'   code 0x{pc:08X} ({fn_of(pc)}) via r13, op {op}')
                    if ra == 2 and r2 and (r2 + s16(imm)) & 0xFFFFFFFF == tgt:
                        print(f'   code 0x{pc:08X} ({fn_of(pc)}) via r2, op {op}')
                if op == 18 or op == 16:   # branches to the target
                    if op == 18:
                        li = w & 0x03FFFFFC
                        li = li - 0x04000000 if li & 0x02000000 else li
                        dest = (li if w & 2 else pc + li) & 0xFFFFFFFF
                    else:
                        bd = w & 0xFFFC
                        bd = bd - 0x10000 if bd & 0x8000 else bd
                        dest = (bd if w & 2 else pc + bd) & 0xFFFFFFFF
                    if dest == tgt:
                        print(f'   code 0x{pc:08X} ({fn_of(pc)}) branch{" (link)" if w & 1 else ""}')
                if rd in hi and op != 15 and not (op in (14, 24) and ra == rd) and op not in (36, 37, 38, 39, 44, 45, 52, 53, 54, 55):
                    hi.pop(rd, None)
    return 0


if __name__ == '__main__':
    sys.exit(main())
