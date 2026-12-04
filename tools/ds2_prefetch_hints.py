#!/usr/bin/env python3
"""ds2-nx (2026-12-01, the parallel-for's tail / lead 22): prefetch hints at the head of hot guest loops that walk
records and the objects they point to (the render list's walk, whose dearest job is on the parallel-for join's
critical path). Each hint reads only what the original reads a few iterations later (the same fields, with the same
bounds checks) and asks for the lines with __builtin_prefetch: no store, no change of any value, so exact. Inserted
right after the loop's REX_LOOP_BARRIER_W() at its label; a site whose label or first statement is not the expected
one is left out (a warning), so a regenerated tree that changed is not patched blindly. Idempotent (a marker).
  python3 tools/ds2_prefetch_hints.py --gen app/generated/default [--check] [--remove]
--remove takes every inserted block out again (the tree as the generator left it).
"""
import argparse, glob, os, re, sys

MARK = '// ds2-nx prefetch hints (tools/ds2_prefetch_hints.py)'
SITES = [
    # sub_82F26790's outer loop: records of 72 bytes at L32(r20 + 92) + r18 (index r16 of r15); each names an object
    # through the table L32(r20 + 308) .. L32(r20 + 312) by its u16 at +0 (the loop's first touches miss: the record's
    # +12, the object's +28 then +0).
    ('sub_82F26790', 'loc_82F268A0', [
        '{  ' + MARK + ': the records three ahead, the object of the record two ahead',
        '\tconst uint32_t pf_recs = REX_LOAD_D_U32(r20.u32, 92);',
        '\tif (r16.s32 + 3 < r15.s32) {',
        '\t\t__builtin_prefetch(REX_RAW_ADDR(pf_recs + r18.u32 + 216));',
        '\t\t__builtin_prefetch(REX_RAW_ADDR(pf_recs + r18.u32 + 216 + 64));',
        '\t}',
        '\tif (r16.s32 + 2 < r15.s32) {',
        '\t\tconst uint32_t pf_idx = uint32_t(REX_LOAD_D_U16(pf_recs + r18.u32 + 144, 0)) << 2;',
        '\t\tconst uint32_t pf_tb = REX_LOAD_D_U32(r20.u32, 308), pf_te = REX_LOAD_D_U32(r20.u32, 312);',
        '\t\tif (pf_idx < pf_te - pf_tb) {',
        '\t\t\tconst uint32_t pf_obj = REX_LOAD_U32(pf_tb + pf_idx);',
        '\t\t\tif (pf_obj) __builtin_prefetch(REX_RAW_ADDR(pf_obj));',
        '\t\t}',
        '\t}',
        '}',
    ]),
    # sub_82F26790's inner loop over passes: records of 160 bytes from r30 - 128 (r26 left, this one included), the
    # pass's object at L32(r30) (its vtable word, the function's hottest miss).
    ('sub_82F26790', 'loc_82F26AD0', [
        '{  ' + MARK + ': the object of the pass two ahead, the record four ahead',
        '\tif (r26.u32 > 2) {',
        '\t\tconst uint32_t pf_obj = REX_LOAD_D_U32(r30.u32, 320);',
        '\t\tif (pf_obj) __builtin_prefetch(REX_RAW_ADDR(pf_obj));',
        '\t}',
        '\tif (r26.u32 > 4) {',
        '\t\t__builtin_prefetch(REX_RAW_ADDR(r30.u32 + 640 - 128));',
        '\t\t__builtin_prefetch(REX_RAW_ADDR(r30.u32 + 640 - 64));',
        '\t\t__builtin_prefetch(REX_RAW_ADDR(r30.u32 + 640));',
        '\t}',
        '}',
    ]),
]

def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('--gen', required=True)
    ap.add_argument('--check', action='store_true')
    ap.add_argument('--remove', action='store_true')
    a = ap.parse_args()
    files = sorted(glob.glob(os.path.join(a.gen, '*_recomp.*.cpp')))
    if a.remove:
        removed = 0
        for p in files:
            text = open(p, encoding='utf-8', errors='replace').read()
            if MARK not in text:
                continue
            lines, out, skip = text.split('\n'), [], False
            for l in lines:
                if not skip and l.startswith('\t{  ' + MARK):
                    skip = True
                    removed += 1
                    continue
                if skip:
                    if l == '\t}':
                        skip = False
                    continue
                out.append(l)
            open(p, 'w', encoding='utf-8', newline='\n').write('\n'.join(out))
        print(f'ds2_prefetch_hints: {removed} blocks removed')
        return
    done = skipped = present = 0
    for func, label, code in SITES:
        path = None
        for p in files:
            if f'DEFINE_REX_FUNC({func}) {{' in open(p, encoding='utf-8', errors='replace').read():
                path = p
                break
        if not path:
            print(f'ds2_prefetch_hints: {func} not found: left out', file=sys.stderr); skipped += 1; continue
        lines = open(path, encoding='utf-8').read().split('\n')
        start = lines.index(f'DEFINE_REX_FUNC({func}) {{')
        end = next(i for i in range(start, len(lines)) if lines[i] == '}')
        try:
            at = next(i for i in range(start, end) if lines[i] == f'{label}:')
        except StopIteration:
            print(f'ds2_prefetch_hints: {func} {label} not found: left out', file=sys.stderr); skipped += 1; continue
        if lines[at + 1].strip() != 'REX_LOOP_BARRIER_W();':
            print(f'ds2_prefetch_hints: {func} {label}: not the expected loop head: left out', file=sys.stderr)
            skipped += 1; continue
        if MARK in lines[at + 2]:
            present += 1; continue
        if not a.check:
            lines[at + 2:at + 2] = ['\t' + c for c in code]
            open(path, 'w', encoding='utf-8', newline='\n').write('\n'.join(lines))
        done += 1
    print(f'ds2_prefetch_hints{" (check only)" if a.check else ""}: {done} sites, {present} already there, '
          f'{skipped} left out')

if __name__ == '__main__':
    main()
