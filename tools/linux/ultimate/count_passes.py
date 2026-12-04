"""Counts, for each pass of renut_nx_ultimate_base's deko3d_glsl_opt.py that ds2-nx does not have, how many of our
GLSL files it changes when applied alone. Read only: writes nothing. usage: count_passes.py <their script> <glsl dir>"""
import importlib.util
import os
import sys
import time

spec = importlib.util.spec_from_file_location('ult', sys.argv[1])
o = importlib.util.module_from_spec(spec)
spec.loader.exec_module(o)
src = sys.argv[2]
ours = {'scale1', 'fragscale', 'alpha', 'tess', 'bonerow', 'vszero', 'vsout', 'pszero', 'pred', 'predmul', 'sext',
        'bool01', 'sel', 'alphamask', 'earlyhoist', 'ifmerge', 'dowhile', 'selsame', 'deadcomp', 'guardsel',
        'lightbranch', 'nullps', 'txq', 'earlyz', 'gpr32', 'bonesel', 'aw4'}
texts = {f: open(os.path.join(src, f)).read() for f in sorted(os.listdir(src))}
only = set(sys.argv[3].split(',')) if len(sys.argv) > 3 else None
for name, fn in o.PASSES:
    if name in ours or (only and name not in only):
        continue
    st = o.STAGE_OF.get(name)
    n = err = 0
    first = []
    t0 = time.time()
    for f, t in texts.items():
        stage = 'vert' if f.startswith('vs_') else 'frag'
        if st and st != stage:
            continue
        try:
            r = fn(t, f[3:19].upper()) if fn.__code__.co_argcount >= 2 else fn(t)
        except Exception:
            err += 1
            continue
        if r != t:
            n += 1
            if len(first) < 3:
                first.append(f)
    print(f'{name:12s} changes {n:5d}  errors {err}  {time.time() - t0:5.1f}s  {" ".join(first)}', flush=True)
