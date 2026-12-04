#!/usr/bin/env python3
"""ds2-nx (2026-12-02): the table of ds2_const_fold's neutral constants, made from frame dumps.

  python3 tools/ds2_const_fold_table.py --dumps DIR --list pipeline_list.bin [--glsl out/deko3d_shaders/glsl_opt] --out FILE.inc

DIR holds folders with a frame dump's frames.txt and constants.txt (ds2_framedump_at_s: one place each; the first frame is
read). For every pixel shader drawn there: the components of its float registers that are always 0, 1 or -1 (the core), and
those that are in nine draws out of ten (the common set, when it gains more). Each is compiled by the PC's uam in the shader's
most used variant; a set that saves at least --min instructions, or a fetch, is written as an entry (the common set first).
The renderer compares a draw's constants with the entry bit for bit before it takes the folded variant, so a place no dump has
seen draws as before. Register numbers and 0 / 1 / -1 only: no game data in the table.

Needs the GLSL of the shaders and the built uam (the build machine)."""
import argparse
import collections
import concurrent.futures
import glob
import os
import re
import sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import deko3d_shader_stats as st  # noqa: E402
import deko3d_variant_cache as dvc  # noqa: E402

VALUE = {'0': 0.0, '1': 1.0, '-1': -1.0}
# Written by hand in ds2_const_fold.cpp.
BY_HAND = {'0FC83C1F38479BB0', '2A65512B7C8383EA', 'FA107287E1D18229', 'EE8ADD636642387A', '0FFCA92DD78CEC9D',
           '0924A1653A86CC29', '123BD960F106C5B7'}


def read_dumps(folder):
    """{pixel shader: {its constants' text: draws}}"""
    uses = collections.defaultdict(collections.Counter)
    for path in sorted(glob.glob(os.path.join(folder, '*', ''))):
        constants = {}
        for line in open(path + 'constants.txt'):
            key, _, text = line.partition(' ')
            if text.lstrip().startswith('p'):
                constants[key] = text.strip()
        frame = 0
        for line in open(path + 'frames.txt'):
            frame += line.startswith('D 0 ')
            m = re.search(r' ps (\w+) .* pc (\w+)', line)
            if frame <= 1 and m and m.group(2) in constants:
                uses[m.group(1)][constants[m.group(2)]] += 1
    return uses


def neutral(sets, share):
    """{register: [0.0 / 1.0 / -1.0 / None] * 4} of the components with one neutral value in 'share' of the draws."""
    parsed = [({int(x.split('=')[0][1:]): x.split('=')[1].split(',') for x in text.split()}, n) for text, n in sets.items()]
    total = sum(n for _, n in parsed)
    out = {}
    for reg in parsed[0][0]:
        comps = []
        for k in range(4):
            values = collections.Counter()
            for regs, n in parsed:
                if reg in regs:
                    values[regs[reg][k]] += n
            value, n = values.most_common(1)[0]
            comps.append(VALUE.get(value) if n >= share * total else None)
        if any(c is not None for c in comps):
            out[reg] = comps
    return out


def fold(glsl, regs):
    """As ds2_const_fold.cpp Apply."""
    for reg, comps in regs.items():
        name = f'g_UboPixel.v[{reg}u]'
        glsl = glsl.replace(name, 'vec4(%s)' % ', '.join(
            '%.1f' % c if c is not None else f'{name}@.{"xyzw"[k]}' for k, c in enumerate(comps)))
    return glsl.replace('@', '')


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument('--dumps', required=True)
    ap.add_argument('--list', required=True)
    ap.add_argument('--glsl', default=os.path.join(dvc.ROOT, 'out', 'deko3d_shaders', 'glsl_opt'))
    ap.add_argument('--out', required=True)
    ap.add_argument('--min', type=int, default=5, help='instructions a set must save')
    a = ap.parse_args()
    st.TABLE = st.opcode_table()
    uses = read_dumps(a.dumps)
    pipelines = dvc.read_list(a.list, False, ())

    def text_of(kind, h):
        path = os.path.join(a.glsl, f'{kind}_{h}.glsl')
        return open(path, encoding='utf-8').read() if os.path.isfile(path) else None

    def stats(glsl, defines):
        _, dksh, _ = dvc.compile_one((0, 'frag', dvc.variant_text(glsl, defines).encode()))
        if not dksh:
            return None
        r = st.dksh_stats(dksh)
        return r['instr'], r['classes'].get('tex', 0), r['gprs']

    def job(ps):
        glsl = text_of('ps', ps)
        if ps in BY_HAND or glsl is None or 'g_UboPixel' not in glsl:
            return None
        variants = collections.Counter()
        for (vs, p), spec in pipelines:
            vs_text = text_of('vs', vs) if p == ps else None
            if vs_text:
                variants[dvc.variant_defines(dvc.spec_defaults(glsl), dvc.stage_spec('ps', spec, vs_text, glsl))] += 1
        defines = variants.most_common(1)[0][0] if variants else ''
        now = stats(glsl, defines)
        if not now:
            return None
        entries = []
        core = neutral(uses[ps], 1.0)
        common = neutral(uses[ps], 0.9)
        best = stats(fold(glsl, core), defines) if core else None
        base = best if best else now
        if common != core:
            c = stats(fold(glsl, common), defines)
            if c and (base[0] - c[0] >= a.min or c[1] < base[1]):
                entries.append((common, c))
        if best and (now[0] - best[0] >= a.min or best[1] < now[1]):
            entries.append((core, best))
        return (ps, now, entries, sum(uses[ps].values())) if entries else None

    with concurrent.futures.ThreadPoolExecutor(max(1, (os.cpu_count() or 4) - 2)) as pool:
        rows = [r for r in pool.map(job, sorted(uses)) if r]
    regs, entries = [], []
    for ps, now, sets, draws in rows:
        for folded, r in sets:
            first = len(regs)
            for reg, comps in sorted(folded.items()):
                known = sum(1 << k for k, c in enumerate(comps) if c is not None)
                regs.append('{%d, {%s}, %d}' % (reg, ', '.join('%g' % (c or 0.0) for c in comps), known))
            entries.append('    {0x%sull, kTableRegs + %d, %d},  // %d -> %d instructions, %d -> %d fetches' %
                           (ps, first, len(regs) - first, now[0], r[0], now[1], r[1]))
    with open(a.out, 'w', encoding='utf-8') as f:
        f.write('// Made by tools/ds2_const_fold_table.py from frame dumps: do not edit. {register, {x, y, z, w}, the components\n'
                '// compared (bit 0 = x)}, then {pixel shader, its registers}.\n')
        f.write('constexpr Reg kTableRegs[] = {\n')
        for i in range(0, len(regs), 4):
            f.write('    ' + ', '.join(regs[i:i + 4]) + ',\n')
        f.write('};\n#define DS2_CONST_FOLD_TABLE \\\n')
        f.write(' \\\n'.join(re.sub(r'//(.*)', r'/*\1 */', e) for e in entries) + '\n')
    print(f'{len(uses)} pixel shaders in the dumps; {len(rows)} with a set worth it, {len(entries)} entries, {len(regs)} registers')
    for ps, now, sets, draws in rows:
        print(ps, now, '->', [r for _, r in sets], 'draws', draws)


if __name__ == '__main__':
    main()
