"""Compare two PNG pictures pixel by pixel (Python standard library only).

  python tools/pngdiff.py A.png B.png [--out diff.png] [--region x0,y0,x1,y1]

Prints: pixels that differ, those off by more than 8 levels, mean absolute difference, max, and the
bounding box of the differing pixels. Exit 0 when identical, 1 when they differ, 2 on bad input.
Reads 8-bit greyscale / RGB / RGBA, non-interlaced (what the runtime and gxreplay write).
Used for picture checks (replay vs the game's own shot, switch off vs on).
"""
import struct
import sys
import zlib


def read_png(path):
    with open(path, 'rb') as f:
        data = f.read()
    if data[:8] != b'\x89PNG\r\n\x1a\n':
        raise ValueError(f'{path}: not a PNG')
    pos, idat, w = 8, [], 0
    while pos < len(data):
        n, kind = struct.unpack('>I4s', data[pos:pos + 8])
        body = data[pos + 8:pos + 8 + n]
        pos += 12 + n
        if kind == b'IHDR':
            w, h, depth, ctype, _, _, inter = struct.unpack('>IIBBBBB', body)
            if depth != 8 or inter or ctype not in (0, 2, 6):
                raise ValueError(f'{path}: only 8-bit grey / RGB / RGBA, non-interlaced')
            bpp = {0: 1, 2: 3, 6: 4}[ctype]
        elif kind == b'IDAT':
            idat.append(body)
        elif kind == b'IEND':
            break
    raw = zlib.decompress(b''.join(idat))
    stride = w * bpp
    out = bytearray(h * stride)
    prev = bytearray(stride)
    for y in range(h):
        ft = raw[y * (stride + 1)]
        line = bytearray(raw[y * (stride + 1) + 1:(y + 1) * (stride + 1)])
        for i in range(stride):
            a = line[i - bpp] if i >= bpp else 0
            b = prev[i]
            c = prev[i - bpp] if i >= bpp else 0
            if ft == 1:
                line[i] = (line[i] + a) & 255
            elif ft == 2:
                line[i] = (line[i] + b) & 255
            elif ft == 3:
                line[i] = (line[i] + ((a + b) >> 1)) & 255
            elif ft == 4:
                p = a + b - c
                pa, pb, pc = abs(p - a), abs(p - b), abs(p - c)
                line[i] = (line[i] + (a if pa <= pb and pa <= pc else b if pb <= pc else c)) & 255
        out[y * stride:(y + 1) * stride] = line
        prev = line
    # to RGB triples
    if bpp == 3:
        rgb = out
    elif bpp == 4:
        rgb = bytearray(w * h * 3)
        rgb[0::3], rgb[1::3], rgb[2::3] = out[0::4], out[1::4], out[2::4]
    else:
        rgb = bytearray(w * h * 3)
        rgb[0::3] = rgb[1::3] = rgb[2::3] = out
    return w, h, rgb


def write_png(path, w, h, rgb):
    raw = b''.join(b'\x00' + bytes(rgb[y * w * 3:(y + 1) * w * 3]) for y in range(h))

    def chunk(kind, body):
        return struct.pack('>I', len(body)) + kind + body + struct.pack('>I', zlib.crc32(kind + body) & 0xFFFFFFFF)

    with open(path, 'wb') as f:
        f.write(b'\x89PNG\r\n\x1a\n' + chunk(b'IHDR', struct.pack('>IIBBBBB', w, h, 8, 2, 0, 0, 0)) +
                chunk(b'IDAT', zlib.compress(raw, 6)) + chunk(b'IEND', b''))


def main():
    args = sys.argv[1:]
    out = region = None
    if '--out' in args:
        i = args.index('--out')
        out = args[i + 1]
        del args[i:i + 2]
    if '--region' in args:
        i = args.index('--region')
        region = [int(v) for v in args[i + 1].split(',')]
        del args[i:i + 2]
    if len(args) != 2:
        print(__doc__)
        return 2
    wa, ha, a = read_png(args[0])
    wb, hb, b = read_png(args[1])
    if (wa, ha) != (wb, hb):
        print(f'sizes differ: {wa}x{ha} vs {wb}x{hb}; comparing the common top-left area')
    w, h = min(wa, wb), min(ha, hb)
    x0, y0, x1, y1 = region if region else (0, 0, w, h)
    n = big = total = mx = 0
    bx0, by0, bx1, by1 = w, h, -1, -1
    diff = bytearray(w * h * 3) if out else None
    for y in range(y0, min(y1, h)):
        ra, rb = y * wa * 3, y * wb * 3
        for x in range(x0, min(x1, w)):
            ia, ib = ra + x * 3, rb + x * 3
            d = max(abs(a[ia] - b[ib]), abs(a[ia + 1] - b[ib + 1]), abs(a[ia + 2] - b[ib + 2]))
            total += abs(a[ia] - b[ib]) + abs(a[ia + 1] - b[ib + 1]) + abs(a[ia + 2] - b[ib + 2])
            if d:
                n += 1
                big += d > 8
                mx = max(mx, d)
                bx0, by0, bx1, by1 = min(bx0, x), min(by0, y), max(bx1, x), max(by1, y)
                if diff is not None:
                    diff[(y * w + x) * 3:(y * w + x) * 3 + 3] = bytes((min(255, d * 8),) * 3)
    count = (min(x1, w) - x0) * (min(y1, h) - y0)
    box = f', box {bx0},{by0}-{bx1},{by1}' if n else ''
    print(f'{n} of {count} pixels differ ({100.0 * n / count:.3f} %), {big} by > 8, mean abs {total / (3 * count):.4f}, '
          f'max {mx}{box}')
    if out:
        write_png(out, w, h, diff)
    return 1 if n else 0


if __name__ == '__main__':
    sys.exit(main())
