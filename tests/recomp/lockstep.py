"""Compares two translations of the game, function by function, on the same made-up states (lockstep.cpp).

  python tests/recomp/lockstep.py <main.dol> <generated a> <runtime a> <generated b> <runtime b> [--trials 6]

`generated` is a folder shsm_recomp wrote with an empty hle.txt (and the title's symbols.txt beside it), `runtime` the
runtime/ folder that belongs to it, e.g. from `git worktree`. Works in out/lockstep (git-ignored). Exit code 0: no difference.
A run that faults or never ends is not compared; a loop is cut after 3,000 passes in both and what it wrote is compared.
"""
import argparse, collections, concurrent.futures, glob, os, subprocess, sys

ROOT = os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__))))
WORK = os.path.join(ROOT, 'out', 'lockstep')
FLAGS = ('/nologo -TP -DNOMINMAX -DSHSM_DEV_CHECKS=1 -DSHSM_TRACE_ENTRY=0 -DWIN32_LEAN_AND_MEAN -D_CRT_SECURE_NO_WARNINGS '
         '/EHsc /O2 /Ob1 /DNDEBUG -std:c++20 -MT /fp:strict -mavx2 -mfma -w /GS-').split()
SHARDS = 8
LOW = 0x4000  # below normal priority


def tools():
    where = os.path.join(os.environ['ProgramFiles(x86)'], 'Microsoft Visual Studio', 'Installer', 'vswhere.exe')
    vs = subprocess.run([where, '-latest', '-products', '*', '-property', 'installationPath'], capture_output=True, text=True).stdout.strip()
    out = subprocess.run(f'"{vs}\\VC\\Auxiliary\\Build\\vcvars64.bat" >nul 2>&1 && set', shell=True, capture_output=True, text=True).stdout
    env = dict(os.environ)
    env.update(l.split('=', 1) for l in out.splitlines() if '=' in l)
    return vs + r'\VC\Tools\Llvm\x64\bin', env


def build(tag, gen, runtime, bindir, env):
    objs = os.path.join(WORK, 'obj_' + tag)
    os.makedirs(objs, exist_ok=True)
    src = glob.glob(gen + '/*.cpp') + [f'{runtime}/cpu/{x}.cpp' for x in ('cpu_helpers', 'dispatch', 'system')]
    src.append(os.path.join(ROOT, 'tests', 'recomp', 'lockstep.cpp'))

    def one(item):
        obj = os.path.join(objs, f'{item[0]}.obj')
        r = subprocess.run([bindir + r'\clang-cl.exe', *FLAGS, '-I' + gen, '-I' + runtime, '/Fo' + obj, '-c', '--', item[1]],
                           env=env, capture_output=True, text=True, creationflags=LOW)
        if r.returncode:
            sys.exit(r.stdout + r.stderr)
        return obj
    with concurrent.futures.ThreadPoolExecutor(max(1, (os.cpu_count() or 4) * 5 // 8)) as ex:
        done = list(ex.map(one, enumerate(src)))
    rsp, exe = os.path.join(objs, 'link.rsp'), os.path.join(WORK, f'lockstep_{tag}.exe')
    with open(rsp, 'w') as f:
        f.write('\n'.join(f'"{o}"' for o in done))
    subprocess.run([bindir + r'\lld-link.exe', '/nologo', '/subsystem:console', '/stack:67108864', '/out:' + exe, '@' + rsp], env=env, check=True)
    return exe


def run(tag, exe, dol, trials):
    outs = [os.path.join(WORK, f'{tag}.{i}.txt') for i in range(SHARDS)]
    ps = [subprocess.Popen([exe, dol, str(i), str(SHARDS), str(trials), outs[i]], creationflags=LOW) for i in range(SHARDS)]
    try:
        for p in ps:
            if p.wait(300):
                sys.exit(f'{tag}: a run ended with code {p.returncode}')
    finally:
        for p in ps:
            if p.poll() is None:
                p.kill()
    res = {}
    for o in outs:
        for l in open(o):
            w = l.split()
            if w[0] != 'T':
                res[w[0], w[1]] = (int(w[3]), l[l.index('mem'):].strip())
    return res


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument('paths', nargs=5)
    ap.add_argument('--trials', type=int, default=6)
    a = ap.parse_args()
    dol, ga, ra, gb, rb = map(os.path.abspath, a.paths)
    bindir, env = tools()
    ea, eb = build('a', ga, ra, bindir, env), build('b', gb, rb, bindir, env)
    x, y = run('a', ea, dol, a.trials), run('b', eb, dol, a.trials)
    names = {0: 'returned', 2: 'loop cut', 3: 'stopped', 4: 'fault', 5: 'stack', 6: 'endless'}
    print('runs %d, functions %d, ends: %s' % (len(x), len({k[0] for k in x}), {names[k]: n for k, n in collections.Counter(v[0] for v in x.values()).items()}))
    same_kind = [k for k in x if k in y and x[k][0] < 4 and y[k][0] < 4]
    bad = [k for k in same_kind if x[k] != y[k]]
    only = [k for k in x if k not in y or (x[k][0] < 4) != (y[k][0] < 4)]
    print('compared %d, different %d in %d functions, comparable in one build only %d' % (len(same_kind), len(bad), len({k[0] for k in bad}), len(only)))
    for k in (bad + only)[:12]:
        print(' ', *k, x[k], y.get(k))
    return 1 if bad or only or len(x) != len(y) or not same_kind else 0


if __name__ == '__main__':
    sys.exit(main())
