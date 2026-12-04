"""Applies some of renut_nx_ultimate_base's GLSL passes to a copy of a package's GLSL, to measure them on the console.
usage: apply_ult.py <their deko3d_glsl_opt.py> <glsl dir in> <glsl dir out> <pass,pass,...> [CONST=VALUE ...]
CONST=VALUE changes a specialization constant's default in the text (e.g. 977=1: earlykill on for every draw)."""
import importlib.util
import os
import sys

spec = importlib.util.spec_from_file_location('ult', sys.argv[1])
o = importlib.util.module_from_spec(spec)
spec.loader.exec_module(o)
src, dst, names = sys.argv[2], sys.argv[3], sys.argv[4].split(',')
consts = dict(a.split('=') for a in sys.argv[5:])
fns = dict(o.PASSES)
os.makedirs(dst, exist_ok=True)
count = {n: 0 for n in names}
for f in sorted(os.listdir(src)):
    t = open(os.path.join(src, f)).read()
    stage = 'vert' if f.startswith('vs_') else 'frag'
    for n in names:
        st = o.STAGE_OF.get(n)
        if st and st != stage:
            continue
        r = fns[n](t)
        if r != t:
            count[n] += 1
        t = r
    for c, v in consts.items():
        t = t.replace(f'#define SPIRV_CROSS_CONSTANT_ID_{c} 0u\n', f'#define SPIRV_CROSS_CONSTANT_ID_{c} {v}u\n')
        t = t.replace(f'#define SPIRV_CROSS_CONSTANT_ID_{c} 1u\n', f'#define SPIRV_CROSS_CONSTANT_ID_{c} {v}u\n')
    open(os.path.join(dst, f), 'w').write(t)
print(count)
