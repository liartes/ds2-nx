#!/usr/bin/env python3
"""ds2-nx (2026-12-02, the CPU studies' lead 10): the generated code's calls of RtlEnterCriticalSection and
RtlLeaveCriticalSection as DS2_CS_ENTER / DS2_CS_LEAVE (app/src/cpu/ds2_inline_critsec.h: the uncontended case inline,
the export otherwise; off the Switch or with DS2_NO_INLINE_CRITSEC defined the export always).

  python tools/inline_critsec.py --gen app/generated/default [--restore]

Run last by tools/post_codegen.py; --restore puts the plain calls back first (the other passes know the exports' names).
Only files that change are written."""
import argparse
import glob
import os
import re

NAMES = {'__imp__RtlEnterCriticalSection': 'DS2_CS_ENTER', '__imp__RtlLeaveCriticalSection': 'DS2_CS_LEAVE'}
INCLUDE = '#include "cpu/ds2_inline_critsec.h"\n'


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('--gen', required=True)
    ap.add_argument('--restore', action='store_true')
    a = ap.parse_args()
    sites = files = written = 0

    def write(path, text, old):
        nonlocal written
        if text != old:
            open(path, 'w', encoding='utf-8', newline='').write(text)
            written += 1

    for path in sorted(glob.glob(os.path.join(a.gen, '*_recomp.*.cpp'))):
        text = old = open(path, encoding='utf-8', newline='').read()
        n = 0
        for name, macro in NAMES.items():
            text = re.sub(r'^(\s*)' + macro + r'\(ctx, base\);', r'\1' + name + '(ctx, base);', text, flags=re.M)
            if not a.restore:
                text, k = re.subn(r'^(\s*)' + name + r'\(ctx, base\);', r'\1' + macro + '(ctx, base);', text, flags=re.M)
                n += k
        write(path, text, old)
        # The include goes at the end of the file's own declarations header: the lines of the .cpp stay where they are
        # (GCC drops the PGO profile of a function whose line changed).
        header = os.path.join(a.gen, re.match(r'#include "([^"]+)"', text).group(1))
        htext = hold = open(header, encoding='utf-8', newline='').read()
        htext = htext.replace(INCLUDE, '')
        if n:
            htext += ('' if htext.endswith('\n') else '\n') + INCLUDE
            sites += n
            files += 1
        write(header, htext, hold)
    print(f'inline_critsec: {"restored" if a.restore else f"{sites} sites in {files} files"}, {written} files written')


if __name__ == '__main__':
    main()
