#!/usr/bin/env python3
"""Hash a disc image that is split into parts (CleanRip .part0.iso, .part1.iso, ...) as one stream
and compare with CleanRip's -dumpinfo.txt. Reads only; writes nothing.

    python -I tools/disc/hash_split.py "<dir>/<name>.part0.iso" [--dumpinfo "<dir>/<name>-dumpinfo.txt"]

The parts are found by counting up from part0 until one is missing. Exit code 0 = MD5 and SHA-1
match the dump info (or no dump info given), 1 = mismatch.
"""
import argparse
import hashlib
import os
import re
import sys
import time


def parts_of(first):
    m = re.match(r"(.*)\.part0\.iso$", first, re.I)
    if not m:
        return [first]
    out, i = [], 0
    while os.path.isfile(f"{m.group(1)}.part{i}.iso"):
        out.append(f"{m.group(1)}.part{i}.iso")
        i += 1
    return out


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("image")
    ap.add_argument("--dumpinfo")
    a = ap.parse_args()
    parts = parts_of(a.image)
    total = sum(os.path.getsize(p) for p in parts)
    md5, sha1 = hashlib.md5(), hashlib.sha1()
    done, t0 = 0, time.time()
    for p in parts:
        with open(p, "rb") as f:
            while True:
                b = f.read(16 << 20)
                if not b:
                    break
                md5.update(b)
                sha1.update(b)
                done += len(b)
        print(f"  {os.path.basename(p)}: {os.path.getsize(p):,} bytes ({done * 100 // total} %, {time.time() - t0:.0f} s)",
              flush=True)
    print(f"{len(parts)} parts, {total:,} bytes")
    print(f"MD5  {md5.hexdigest()}")
    print(f"SHA1 {sha1.hexdigest()}")
    if not a.dumpinfo:
        return 0
    info = open(a.dumpinfo, encoding="utf-8", errors="replace").read()
    want_md5 = re.search(r"MD5:\s*([0-9a-fA-F]{32})", info)
    want_sha1 = re.search(r"SHA-1:\s*([0-9a-fA-F]{40})", info)
    ok = bool(want_md5 and want_sha1 and want_md5.group(1).lower() == md5.hexdigest()
              and want_sha1.group(1).lower() == sha1.hexdigest())
    print("dump info:", "MATCH" if ok else "MISMATCH")
    return 0 if ok else 1


if __name__ == "__main__":
    sys.exit(main())
