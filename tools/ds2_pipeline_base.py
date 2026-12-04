#!/usr/bin/env python3
"""ds2-nx (2026-12-02): the pipeline list built into the NRO (app/src/renut_engine/gpu/render/ds2_pipeline_base.inc).

  python3 tools/ds2_pipeline_base.py LIST [LIST ...]        (consoles' and Ryujinx's pipeline_list.bin, version 4)

Merges the lists' whole records, each key once, without ds2_const_fold's entry (the key's reserved bits 4-11: an index in
a table that changes with the builds; the game adds the entries itself, render/pipeline.cpp LoadList) and the in-run A/B
bits 0-1, and writes them zstd-compressed as a C array. A record holds shader hashes, render states and a vertex layout: no game
code or data. The zstd command does the compression."""
import os
import struct
import subprocess
import sys

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
sys.path.insert(0, os.path.join(ROOT, 'tools', 'linux'))
sys.path.insert(0, os.path.join(ROOT, 'tools'))
import pipeline_list_check as plc  # noqa: E402
from deko3d_variant_cache import OFF_RESERVED  # noqa: E402

OUT = os.path.join(ROOT, 'app', 'src', 'renut_engine', 'gpu', 'render', 'ds2_pipeline_base.inc')


def main():
    header, seen, merged = None, set(), []
    for path in sys.argv[1:]:
        data = open(path, 'rb').read()
        h = plc.header_of(data)
        if not h or h[0] != 4 or (header and data[:16] != header):
            sys.exit(f'{path}: not a version 4 list, or another layout')
        header, key_size = data[:16], h[1]
        new = 0
        for _, rec in plc.records(data, key_size, resync=True):
            reserved, = struct.unpack_from('<I', rec, OFF_RESERVED)
            rec = rec[:OFF_RESERVED] + struct.pack('<I', reserved & 12) + rec[OFF_RESERVED + 4:]
            if rec[:key_size] not in seen:
                seen.add(rec[:key_size])
                merged.append(rec)
                new += 1
        print(f'{path}: {new} new pipelines')
    if not merged:
        sys.exit(__doc__)
    merged.sort(key=lambda r: (r[8:16], r))  # by pixel shader: the same inputs make the same file, and it compresses better
    raw = header + b''.join(struct.pack('<I', len(r)) + r for r in merged)
    packed = subprocess.run(['zstd', '-19', '--ultra', '-q', '-c'], input=raw, stdout=subprocess.PIPE, check=True).stdout
    with open(OUT, 'w') as f:
        f.write(f'// Made by tools/ds2_pipeline_base.py: do not edit. {len(merged)} pipelines (shader hashes and render states), zstd.\n')
        f.write(f'constexpr size_t kBaseListSize = {len(raw)};\nconstexpr unsigned char kBaseList[] = {{\n')
        for i in range(0, len(packed), 32):
            f.write(','.join(str(b) for b in packed[i:i + 32]) + ',\n')
        f.write('};\n')
    print(f'{OUT}: {len(merged)} pipelines, {len(raw)} bytes, {len(packed)} compressed')


if __name__ == '__main__':
    main()
