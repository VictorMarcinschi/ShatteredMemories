"""Read the game's .arc packs (data.arc, igc.arc) from the user's own extracted disc.

  python -I tools/disc/arc.py <pack.arc> list
  python -I tools/disc/arc.py <pack.arc> grep <text> [text ...]     entries containing the ASCII / UTF-16BE text
  python -I tools/disc/arc.py <pack.arc> get <hash> <out file>

Layout (little-endian): u32 0xFA10, u32 count, u32 data start, u32 0; then per entry u32 name hash,
u32 offset, u32 stored size, u32 full size (0 = stored as is, else zlib).
"""
import struct
import sys
import zlib
from concurrent.futures import ProcessPoolExecutor


def entries(path):
    with open(path, 'rb') as f:
        magic, n, _, _ = struct.unpack('<4I', f.read(16))
        if magic != 0xFA10:
            sys.exit(f'{path}: not a pack (magic {magic:#x})')
        return [struct.unpack('<4I', f.read(16)) for _ in range(n)]


def read(path, e):
    with open(path, 'rb') as f:
        f.seek(e[1])
        d = f.read(e[2])
    return zlib.decompress(d) if e[3] else d


def find(args):
    path, e, pats = args
    d = read(path, e)
    return e, [p for p in pats if d.find(p) >= 0], d[:16].hex()


def main():
    path, cmd = sys.argv[1:3]
    es = entries(path)
    if cmd == 'list':
        for e in es:
            print(f'{e[0]:08X} offset {e[1]:08X} stored {e[2]:9d} full {e[3] or e[2]:9d}')
    elif cmd == 'get':
        e = next(x for x in es if x[0] == int(sys.argv[3], 16))
        with open(sys.argv[4], 'wb') as f:
            f.write(read(path, e))
    elif cmd == 'grep':
        pats = [p.encode() for p in sys.argv[3:]] + [p.encode('utf-16-be') for p in sys.argv[3:]]
        with ProcessPoolExecutor(6) as ex:
            for e, hit, head in ex.map(find, [(path, e, pats) for e in es], chunksize=16):
                if hit:
                    print(f'{e[0]:08X} full {e[3] or e[2]:9d} head {head} ', hit)


if __name__ == '__main__':
    main()
