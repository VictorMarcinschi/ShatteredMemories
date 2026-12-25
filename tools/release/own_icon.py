"""Draws frontend/icon/own.ico, the project's own icon: a pane of ice, cracked. Nothing here comes from the game.

  python tools/release/own_icon.py
"""
import math
import os
import struct
import zlib

SIZES = 256, 64, 48, 32, 24, 16
HUB = (112, 118)  # where the cracks meet
RIM = [(128, 24), (214, 72), (218, 170), (138, 232), (46, 186), (38, 78)]
LIGHT = [0.95, 0.62, 0.40, 0.55, 0.34, 0.76]


def shard(k):
    """Rim corner k, the next one and the hub, pulled a little towards their middle so that a gap stays."""
    p = [RIM[k], RIM[(k + 1) % 6], HUB]
    mx, my = sum(a[0] for a in p) / 3, sum(a[1] for a in p) / 3
    out = 3 if k != 1 else 14  # one piece has come loose
    d = math.hypot(mx - HUB[0], my - HUB[1])
    ox, oy = (mx - HUB[0]) / d * out, (my - HUB[1]) / d * out
    return [(mx + (x - mx) * .92 + ox, my + (y - my) * .92 + oy) for x, y in p]


SHARDS = [shard(k) for k in range(6)]


def edge(p, x, y):
    """Distance to the nearest side, positive inside."""
    best = 1e9
    s = sum(p[i][0] * p[(i + 1) % 3][1] - p[(i + 1) % 3][0] * p[i][1] for i in range(3))
    for i in range(3):
        (ax, ay), (bx, by) = p[i], p[(i + 1) % 3]
        d = ((bx - ax) * (y - ay) - (by - ay) * (x - ax)) / math.hypot(bx - ax, by - ay)
        best = min(best, d if s > 0 else -d)
    return best


def pixel(x, y, soft):
    t = math.hypot(x - 128, y - 120) / 180
    c = [20 - 14 * t, 34 - 22 * t, 48 - 28 * t]
    for p, l in zip(SHARDS, LIGHT):
        d = edge(p, x, y)
        a = min(1, max(0, d / soft + .5))
        if a:
            rim = max(0, 1 - d / 7)
            g = l + .18 * (128 - y) / 128 + .45 * rim
            ice = [150 * g + 40 * rim, 205 * g + 30 * rim, 235 * g + 20 * rim]
            c = [min(255, c[q] * (1 - a) + ice[q] * a) for q in range(3)]
    r = 44
    q = math.hypot(max(0, abs(x - 128) - 128 + r), max(0, abs(y - 128) - 128 + r))
    return [max(0, v) for v in c] + [255 * min(1, max(0, (r - q) / soft + .5))]


def draw(n):
    s, k = 256 / n, 1 if n == 256 else 4
    o = bytearray()
    for y in range(n):
        o.append(0)
        for x in range(n):
            t = [0] * 4
            for j in range(k):
                for i in range(k):
                    v = pixel((x + (i + .5) / k) * s, (y + (j + .5) / k) * s, max(1.5, s / k))
                    t = [t[q] + (v[q] * v[3] if q < 3 else v[3]) for q in range(4)]
            o += bytes([round(t[q] / t[3]) if t[3] else 0 for q in range(3)] + [round(t[3] / k / k)])
    chunk = lambda name, b: struct.pack('>I', len(b)) + name + b + struct.pack('>I', zlib.crc32(name + b))
    return (b'\x89PNG\r\n\x1a\n' + chunk(b'IHDR', struct.pack('>IIBBBBB', n, n, 8, 6, 0, 0, 0)) +
            chunk(b'IDAT', zlib.compress(bytes(o), 9)) + chunk(b'IEND', b''))


def main():
    pngs = [draw(n) for n in SIZES]
    at = 6 + 16 * len(pngs)
    head = struct.pack('<HHH', 0, 1, len(pngs))
    for n, p in zip(SIZES, pngs):
        head += struct.pack('<BBBBHHII', n & 255, n & 255, 0, 0, 1, 32, len(p), at)
        at += len(p)
    path = os.path.join(os.path.dirname(__file__), '..', '..', 'frontend', 'icon', 'own.ico')
    with open(path, 'wb') as f:
        f.write(head + b''.join(pngs))


if __name__ == '__main__':
    main()
