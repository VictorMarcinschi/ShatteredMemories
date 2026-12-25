#!/usr/bin/env python3
"""Disassemble address ranges of a DOL with GNU objdump (powerpc-eabi, Broadway). Reads only.

    python -I tools/dol/disasm.py <dol> <start> <end|+size> [<start> <end|+size> ...] [--symbols dtk symbols.txt]

With --symbols, a bare start address is extended to the dtk function containing it and the
listing carries the dtk name. Output goes to stdout.
"""
import argparse
import os
import re
import struct
import subprocess
import sys
import tempfile

OBJDUMP = r'D:\Tools\powerpc-eabi\bin\powerpc-eabi-objdump.exe'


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


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('dol')
    ap.add_argument('ranges', nargs='+')
    ap.add_argument('--symbols')
    a = ap.parse_args()
    read = load_dol(a.dol)
    fns = []
    if a.symbols:
        for l in open(a.symbols, encoding='utf-8', errors='replace'):
            m = re.match(r'(\S+) = (\S+):0x([0-9A-F]+); // type:function size:0x([0-9A-F]+)', l)
            if m:
                fns.append((int(m.group(3), 16), int(m.group(4), 16), m.group(1)))
        fns.sort()
    items = []
    i = 0
    while i < len(a.ranges):
        start = int(a.ranges[i], 16)
        nxt = a.ranges[i + 1] if i + 1 < len(a.ranges) else None
        if nxt and (nxt.startswith('+') or int(nxt, 16) > start):
            end = start + int(nxt[1:], 16) if nxt.startswith('+') else int(nxt, 16)
            i += 2
            items.append((start, end, f'{start:08X}'))
        else:
            i += 1
            for fa, fs, fn in fns:
                if fa <= start < fa + fs:
                    items.append((fa, fa + fs, fn))
                    break
            else:
                items.append((start, start + 0x100, f'{start:08X}'))
    for start, end, name in items:
        b = read(start, end - start)
        if b is None:
            print(f'; {name}: 0x{start:08X} not in the DOL')
            continue
        fd, tmp = tempfile.mkstemp(suffix='.bin')
        os.write(fd, b)
        os.close(fd)
        try:
            out = subprocess.run([OBJDUMP, '-D', '-b', 'binary', '-m', 'powerpc', '-M', 'broadway,raw', '-EB',
                                  f'--adjust-vma=0x{start:X}', tmp], capture_output=True, text=True)
        finally:
            os.unlink(tmp)
        print(f'; ---- {name} 0x{start:08X}..0x{end:08X}')
        for line in out.stdout.splitlines():
            if re.match(r'\s*[0-9a-f]+:\s', line):
                print(line.replace('\t', ' ' * 2))
    return 0


if __name__ == '__main__':
    sys.exit(main())
