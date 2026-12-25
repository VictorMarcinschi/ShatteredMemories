#!/usr/bin/env python3
"""List the RSO module imports that selfile.sel does not export, with every relocation site. Reads only.

    python -I tools/dol/rso_unresolved.py <dir with *.rso and selfile.sel> [--out report.txt] [--json out.json]

For each import name that is missing from selfile.sel's exports: which modules import it, whether any
module exports it itself, and every external relocation that refers to it (module, section, offset,
type, addend, and the instruction / data word at the site). The module's own `_unresolved` entry
(header prolog / epilog / unresolved fields) is printed per module, since the SDK linker may point
unresolved references there. Layout as in tools/dol/rsoinfo.py.
"""
import argparse
import json
import os
import struct
import sys
from collections import defaultdict

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from rsoinfo import parse, REL_NAMES  # noqa: E402


def demangle_hint(n):
    """Class::method from a CodeWarrior mangled name (enough to group; not a full demangler)."""
    if '__' not in n[1:]:
        return n
    i = n.index('__', 1)
    meth, rest = n[:i], n[i + 2:]
    if rest[:1].isdigit():
        j = 0
        while j < len(rest) and rest[j].isdigit():
            j += 1
        ln = int(rest[:j])
        return f'{rest[j:j + ln]}::{meth}'
    return meth


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('dir')
    ap.add_argument('--out')
    ap.add_argument('--json')
    a = ap.parse_args()
    sel = parse(os.path.join(a.dir, 'selfile.sel'))
    sel_names = {e['name'] for e in sel['exports']}
    mods = {}
    for fn in sorted(os.listdir(a.dir)):
        if fn.lower().endswith('.rso'):
            mods[fn] = parse(os.path.join(a.dir, fn))
    exported_by = defaultdict(list)
    for fn, m in mods.items():
        for e in m['exports']:
            exported_by[e['name']].append(fn)
    sites = defaultdict(list)       # name -> [(module, sec, off, type, addend, word)]
    importers = defaultdict(set)
    for fn, m in mods.items():
        b = open(m['path'], 'rb').read()
        secs = {s['idx']: s for s in m['sections']}
        cur_sec = None
        imp = m['imports']
        for r in m['ext_rels']:
            # The RSO relocation stream uses DOLPHIN_SECTION (202) to pick the section the following
            # offsets are relative to, like REL; plain entries carry absolute section offsets here.
            if r['type'] == 202:
                cur_sec = r['sym']
                continue
            if r['type'] in (201, 203):
                continue
            if r['sym'] >= len(imp):
                continue
            name = imp[r['sym']]['name']
            if name in sel_names:
                continue
            importers[name].add(fn)
            # find the section containing the offset (RSO ext rels carry module-relative offsets)
            sec = None
            for s in m['sections']:
                if s['off'] and s['off'] <= r['off'] < s['off'] + s['size']:
                    sec = s
                    break
            word = struct.unpack_from('>I', b, r['off'] & ~3)[0] if sec else None
            sites[name].append((fn, sec['idx'] if sec else -1, r['off'] - sec['off'] if sec else r['off'],
                                REL_NAMES.get(r['type'], r['type']), r['addend'], word))
        for i in m['imports']:
            if i['name'] not in sel_names:
                importers[i['name']].add(fn)
    names = sorted(importers, key=lambda n: (demangle_hint(n).split('::')[0], n))
    lines = [f'{len(names)} distinct import names missing from selfile.sel '
             f'({sum(len(sites[n]) for n in names)} relocation sites, {len({f for n in names for f in importers[n]})} modules)']
    by_mod = defaultdict(list)
    for n in names:
        for f in importers[n]:
            by_mod[f].append(n)
    lines.append('')
    lines.append('Per module (header: prolog / epilog / unresolved as section:offset):')
    for f in sorted(by_mod):
        h = mods[f]['header']
        lines.append(f'  {f}: {len(by_mod[f])} names; prolog {h["prolog_sec"]}:0x{h["prolog"]:X} epilog '
                     f'{h["epilog_sec"]}:0x{h["epilog"]:X} unresolved {h["unresolved_sec"]}:0x{h["unresolved"]:X}')
    lines.append('')
    lines.append('Per name:')
    for n in names:
        ex = exported_by.get(n)
        lines.append(f'  {n}  [{demangle_hint(n)}]  imported by {", ".join(sorted(importers[n]))}'
                     f'{"; EXPORTED by " + ", ".join(ex) if ex else ""}')
        for fn, sec, off, t, add, word in sites[n]:
            w = f'{word:08X}' if word is not None else '?'
            lines.append(f'      {fn} sec {sec} +0x{off:05X} {t:10} addend 0x{add:X} word {w}')
    text = '\n'.join(lines) + '\n'
    if a.out:
        open(a.out, 'w', encoding='utf-8').write(text)
        print(lines[0])
    else:
        sys.stdout.write(text)
    if a.json:
        json.dump({n: dict(importers=sorted(importers[n]), exported_by=exported_by.get(n, []),
                           sites=[dict(module=s[0], section=s[1], offset=s[2], type=s[3], addend=s[4]) for s in sites[n]])
                   for n in names}, open(a.json, 'w', encoding='utf-8'), indent=1)
    return 0


if __name__ == '__main__':
    sys.exit(main())
