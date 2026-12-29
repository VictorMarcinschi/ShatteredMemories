#!/usr/bin/env python3
"""Find the addresses of one disc's program in another disc's build of the same game. Reads only.

    shsm_recomp functions <ref.dol> ref.txt <ref analysis.txt>      (and the same for the target, with a first analysis.txt)
    python -I tools/dol/port_title.py <ref.dol> ref.txt <tgt.dol> tgt.txt <address> ...      or  @<file> with addresses in it

Both builds keep the order of their functions. They are paired by their instructions without the fields that hold
addresses: first those that occur once in each, then what lies between two pairs. Within a pair instructions are matched
by position, or by a diff when the lengths differ. A data address is found through every instruction pair that names it
(lis + low half, r13, r2); all must agree, and the count is printed. Offsets into objects that differ between paired
functions are listed at the end, because a fix that reads those objects needs them too.
"""
import collections
import difflib
import re
import struct
import sys

s16 = lambda v: v - 0x10000 if v & 0x8000 else v
IMM = set(range(32, 56)) | {7, 8, 10, 11, 12, 13, 14, 15, 24, 25, 28, 29}


class Dol:
    def __init__(self, path, funcs):
        b = open(path, 'rb').read()
        h = struct.unpack('>18I18I18I', b[:0xD8])
        self.secs = [(h[18 + i], b[h[i]:h[i] + h[36 + i]]) for i in range(18) if h[36 + i]]
        self.funcs = sorted((int(l.split()[1], 16), int(l.split()[2], 16)) for l in open(funcs) if l.startswith('func '))
        # __start's register set-up: lis rX / ori or addi rX for r2 and r13
        self.sda = {}
        entry = struct.unpack('>I', b[0xE0:0xE4])[0]
        for a in range(0x80004000, entry + 0x400, 4):
            w, x = self.word(a), self.word(a + 4)
            if w is None or x is None:
                continue
            r = w >> 21 & 31
            if w >> 26 == 15 and r in (2, 13) and x >> 26 in (14, 24) and (x >> 16 & 31) == r and (x >> 21 & 31) == r:
                self.sda.setdefault(r, ((w & 0xFFFF) << 16) + (x & 0xFFFF if x >> 26 == 24 else s16(x & 0xFFFF)))
        self.words = [[self.word(a) for a in range(s, e, 4)] for s, e in self.funcs]
        self.keys = [hash(tuple(map(mask, w))) for w in self.words]

    def word(self, a):
        for s, d in self.secs:
            if s <= a and a + 4 <= s + len(d):
                return struct.unpack_from('>I', d, a - s)[0]


def mask(w):
    op = w >> 26
    if op == 18: return w & 0xFC000003
    if op == 16: return w & 0xFFFF0003
    if op in (56, 57, 60, 61): return w & 0xFFFFF000
    if op in IMM: return w & 0xFFFF0000
    return w


def pair_up(a, b):
    """Indices of functions that belong together, in order."""
    out = []

    def go(i0, i1, j0, j1):
        while i0 < i1 and j0 < j1 and a[i0] == b[j0]:
            out.append((i0, j0)); i0 += 1; j0 += 1
        tail = []
        while i0 < i1 and j0 < j1 and a[i1 - 1] == b[j1 - 1]:
            i1 -= 1; j1 -= 1; tail.append((i1, j1))
        if i0 < i1 and j0 < j1:
            ca, cb = collections.Counter(a[i0:i1]), collections.Counter(b[j0:j1])
            pos = {k: j for j, k in enumerate(b[j0:j1], j0) if cb[k] == 1}
            uniq = [(i, pos[a[i]]) for i in range(i0, i1) if ca[a[i]] == 1 and a[i] in pos]
            best, prev = [], {}
            import bisect
            keys = []
            for p in uniq:  # longest run that rises in both
                k = bisect.bisect_left(keys, p[1])
                prev[p] = best[k - 1] if k else None
                if k == len(best): best.append(p); keys.append(p[1])
                else: best[k] = p; keys[k] = p[1]
            chain, p = [], best[-1] if best else None
            while p: chain.append(p); p = prev[p]
            if chain:
                i, j = i0, j0
                for x, y in reversed(chain):
                    go(i, x, j, y); out.append((x, y)); i, j = x + 1, y + 1
                go(i, i1, j, j1)
            elif i1 - i0 == j1 - j0:
                out.extend(zip(range(i0, i1), range(j0, j1)))  # changed, but the same number of them
        out.extend(tail)

    sys.setrecursionlimit(10000)
    go(0, len(a), 0, len(b))
    return sorted(out)


def refs(words, sda):
    hi, out = {}, {}
    for i, w in enumerate(words):
        op, rd, ra, imm = w >> 26, w >> 21 & 31, w >> 16 & 31, w & 0xFFFF
        if op == 15 and ra == 0:
            hi[rd] = imm << 16
            continue
        if op == 14 or 32 <= op <= 55:
            if ra in hi: out[i] = (hi[ra] + s16(imm)) & 0xFFFFFFFF
            elif ra in sda: out[i] = (sda[ra] + s16(imm)) & 0xFFFFFFFF
        elif op == 24 and rd in hi: out[i] = hi[rd] | imm
        if (op == 14 or 32 <= op <= 35 or 40 <= op <= 43) and rd in hi: hi.pop(rd)
        if op == 18 and w & 1: hi = {r: v for r, v in hi.items() if r >= 13}
    return out


def main():
    ref, tgt = Dol(sys.argv[1], sys.argv[2]), Dol(sys.argv[3], sys.argv[4])
    want = []
    for x in sys.argv[5:]:
        want += re.findall(r'0x(8[0-9A-Fa-f]{7})\b', open(x[1:], encoding='utf-8').read()) if x[0] == '@' else [x]
    want = list(dict.fromkeys(int(x, 16) for x in want))
    pairs = pair_up(ref.keys, tgt.keys)
    same = sum(ref.keys[i] == tgt.keys[j] for i, j in pairs)
    print(f'functions {len(ref.funcs)} and {len(tgt.funcs)}: {len(pairs)} paired, {same} with the same instructions')
    print('r2, r13: ' + ', '.join(f'0x{d.sda.get(r, 0):08X}' for d in (ref, tgt) for r in (2, 13)))
    code, data, moved = {}, collections.defaultdict(collections.Counter), []
    for i, j in pairs:
        x, y, a, b = ref.words[i], tgt.words[j], ref.funcs[i][0], tgt.funcs[j][0]
        exact = ref.keys[i] == tgt.keys[j]
        if exact: at = [(k, k) for k in range(len(x))]
        else:
            m = difflib.SequenceMatcher(None, [mask(w) for w in x], [mask(w) for w in y], False)
            at = [(p + k, q + k) for p, q, n in m.get_matching_blocks() for k in range(n)]
        code[a] = (b, exact)
        rx, ry = refs(x, ref.sda), refs(y, tgt.sda)
        for p, q in at:
            code.setdefault(a + 4 * p, (b + 4 * q, exact))
            if p in rx and q in ry: data[rx[p]][ry[q]] += 1
            op, ra = x[p] >> 26, x[p] >> 16 & 31
            if x[p] != y[q] and (32 <= op <= 55 or op == 14) and ra not in (0, 1, 2, 13) and p not in rx and q not in ry:
                moved.append((a + 4 * p, b + 4 * q, s16(x[p] & 0xFFFF), s16(y[q] & 0xFFFF)))
    for a in want:
        if a in code: print(f'0x{a:08X} -> 0x{code[a][0]:08X}  code{"" if code[a][1] else ", function changed"}')
        elif a in data: print(f'0x{a:08X} -> ' + ', '.join(f'0x{t:08X} x{n}' for t, n in data[a].most_common(4)) + '  data')
        else: print(f'0x{a:08X} -> ?')
    print(f'\nchanged functions: {len(pairs) - same}')
    for i, j in pairs:
        if ref.keys[i] != tgt.keys[j]:
            print(f'  0x{ref.funcs[i][0]:08X} ({len(ref.words[i])}) 0x{tgt.funcs[j][0]:08X} ({len(tgt.words[j])})')
    pi, pj = {i for i, _ in pairs}, {j for _, j in pairs}
    print('only in the first: ' + ' '.join(f'{f[0]:08X}' for i, f in enumerate(ref.funcs) if i not in pi))
    print('only in the second: ' + ' '.join(f'{f[0]:08X}' for j, f in enumerate(tgt.funcs) if j not in pj))
    print(f'\noffsets that differ: {len(moved)}')
    for m in moved: print('  0x%08X 0x%08X  0x%X 0x%X' % m)


if __name__ == '__main__':
    main()
