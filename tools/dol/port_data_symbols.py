#!/usr/bin/env python3
"""Port data-symbol addresses from a reference DOL to a target DOL through matched functions.
Reads only.

    python -I tools/dol/port_data_symbols.py <ref.dol> <ref symbols.txt(dtk)> <ref names.txt> <ref r2> <ref r13>
                                            <tgt.dol> <tgt r2> <tgt r13> <matches.txt> [--out names.txt]

names.txt: "name 0x8XXXXXXX" lines (the recompiler's title symbols format); data symbols are those
not matched as functions. matches.txt: "name = 0xTARGET" lines from match_functions.py, giving the
target address of reference functions whose bodies are instruction-identical except for address
fields. For every data symbol, each reference function is scanned for a reference to it:
   lis rX, hi ; ... addi/ori/lwz/stw/... rY, lo(rX)     (absolute pair, hi/ha form)
   lwz/stw/addi rY, d(r13 | r2)                          (small data)
The target function's instruction at the same offset gives the target address. Every reference
found must agree; disagreements are reported.
"""
import argparse
import re
import struct
import sys
from collections import defaultdict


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
            out[int(m.group(3), 16)] = int(m.group(4), 16)
    return out


def s16(v):
    return v - 0x10000 if v & 0x8000 else v


def refs(words, r2, r13):
    """Yield (instruction index, absolute address) for every data reference found."""
    hi = {}   # reg -> (value, index) from lis
    for i, w in enumerate(words):
        op, rd, ra, imm = w >> 26, (w >> 21) & 31, (w >> 16) & 31, w & 0xFFFF
        if op == 15 and ra == 0:                       # lis
            hi[rd] = (imm << 16, i)
            continue
        if op == 14 and ra in hi:                      # addi rd, rX, lo
            yield i, (hi[ra][0] + s16(imm)) & 0xFFFFFFFF
        elif op == 24 and ra in hi:                    # ori rd, rX, lo
            yield i, hi[ra][0] | imm
        elif (32 <= op <= 55 or op in (58, 62)) and ra in hi:  # load / store d(rX)
            yield i, (hi[ra][0] + s16(imm)) & 0xFFFFFFFF
        if op in (14, 32, 33, 34, 35, 36, 37, 38, 39, 40, 41, 42, 43, 44, 45, 46, 47, 48, 50, 52, 54):
            if ra == 13:
                yield i, (r13 + s16(imm)) & 0xFFFFFFFF
            elif ra == 2:
                yield i, (r2 + s16(imm)) & 0xFFFFFFFF
        if rd in hi and op != 15 and not (op in (14, 24) and ra == rd):
            # register overwritten by this instruction (approximation: rd is the destination for most ops)
            if op not in (36, 37, 38, 39, 44, 45, 52, 53, 54, 55):  # stores do not write rd
                hi.pop(rd, None)


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('ref_dol'); ap.add_argument('ref_syms'); ap.add_argument('ref_names')
    ap.add_argument('ref_r2'); ap.add_argument('ref_r13')
    ap.add_argument('tgt_dol'); ap.add_argument('tgt_r2'); ap.add_argument('tgt_r13')
    ap.add_argument('matches'); ap.add_argument('--out')
    a = ap.parse_args()
    rref, rtgt = load_dol(a.ref_dol), load_dol(a.tgt_dol)
    fref = dtk_functions(a.ref_syms)
    rr2, rr13, tr2, tr13 = (int(x, 16) for x in (a.ref_r2, a.ref_r13, a.tgt_r2, a.tgt_r13))
    names = {}
    for l in open(a.ref_names, encoding='utf-8', errors='replace'):
        m = re.match(r'\s*(\w+)\s*=?\s*0x([0-9A-Fa-f]{8})', l)
        if m:
            names[m.group(1)] = int(m.group(2), 16)
    matches = {}
    for l in open(a.matches, encoding='utf-8', errors='replace'):
        m = re.match(r'\s*(\w+)\s*=\s*0x([0-9A-Fa-f]{8})', l)
        if m:
            matches[m.group(1)] = int(m.group(2), 16)
    data = {n: v for n, v in names.items() if n not in matches and v >= 0x80000000 and v not in fref}
    # scan every matched function once; collect per reference address the target addresses seen
    seen = defaultdict(list)
    for n, ta in matches.items():
        ra = names[n]
        size = fref.get(ra)
        if not size:
            continue
        wr = struct.unpack(f'>{size // 4}I', rref(ra, size)[:size & ~3])
        wt = struct.unpack(f'>{size // 4}I', rtgt(ta, size)[:size & ~3])
        tref = dict(refs(wt, tr2, tr13))
        for i, addr in refs(wr, rr2, rr13):
            if addr in data.values() and i in tref:
                seen[addr].append((tref[i], n, i))
    out, bad = {}, []
    for n, v in sorted(data.items(), key=lambda kv: kv[1]):
        hits = seen.get(v, [])
        vals = sorted(set(h[0] for h in hits))
        if len(vals) == 1:
            out[n] = vals[0]
            print(f'  {n:24} ref 0x{v:08X} -> 0x{vals[0]:08X}  ({len(hits)} refs, e.g. {hits[0][1]}+{hits[0][2] * 4:#x})')
        elif vals:
            bad.append(n)
            print(f'  CONFLICT {n:15} ref 0x{v:08X} -> {", ".join(f"0x{x:08X}" for x in vals)}: ' +
                  '; '.join(f'{h[1]}+{h[2] * 4:#x}=0x{h[0]:08X}' for h in hits[:6]))
        else:
            bad.append(n)
            print(f'  NO REF   {n:15} ref 0x{v:08X} (not referenced by any matched function)')
    print(f'{len(out)} of {len(data)} data symbols ported, {len(bad)} open: {", ".join(bad)}')
    if a.out:
        with open(a.out, 'w', encoding='utf-8') as f:
            for n, v in out.items():
                f.write(f'{n} = 0x{v:08X}\n')
    return 0


if __name__ == '__main__':
    sys.exit(main())
