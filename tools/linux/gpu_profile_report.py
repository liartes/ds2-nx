#!/usr/bin/env python3
"""ds2-nx (2026-12-01): the GPU profile of a console log (renut_gpu_profile: a "GPU profile: X ms per frame over N
frames" block every period, one "  T ms  label" line per label), averaged over the blocks of a run.
  python3 tools/linux/gpu_profile_report.py <ds2_NNN.log> [--skip 2] [--top 40]
--skip drops the first blocks (the load). Labels are summed per block, then averaged over the blocks kept.
"""
import argparse, collections, re
ap = argparse.ArgumentParser()
ap.add_argument('log'); ap.add_argument('--skip', type=int, default=2); ap.add_argument('--top', type=int, default=40)
a = ap.parse_args()
blocks, cur = [], None
for line in open(a.log, errors='replace'):
    m = re.search(r'GPU profile: ([\d.]+) ms per frame over (\d+) frames', line)
    if m:
        cur = {'_total': float(m[1])}; blocks.append(cur); continue
    m = re.match(r'^\s+([\d.]+) ms  (.+?)\s*$', line)
    if m and cur is not None:
        cur[m[2]] = cur.get(m[2], 0.0) + float(m[1])
    elif cur is not None and line.startswith('['):
        cur = None
kept = [b for b in blocks[a.skip:] if b['_total'] > 5]
if not kept:
    raise SystemExit('no GPU profile blocks')
tot = sum(b['_total'] for b in kept) / len(kept)
avg = collections.Counter()
for b in kept:
    for k, v in b.items():
        if k != '_total': avg[k] += v / len(kept)
print(f'{len(kept)} blocks kept of {len(blocks)}: GPU {tot:.2f} ms a frame')
for k, v in avg.most_common(a.top):
    print(f'  {v:6.3f} ms  {k}')
