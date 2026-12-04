#!/usr/bin/env python3
"""Summarises a session's log: one line per 10 s profiler report (fps, 1 % low, game thread, render thread, GPU,
the limit) with Renut's draws of the same interval, then the averages over a time window.

  python3 tools/linux/profile_summary.py LOG [--from S] [--to S]      (seconds since the first line of the log)
"""
import argparse
import datetime
import re

TIME = re.compile(r'^\[(\d{4}-\d\d-\d\d \d\d:\d\d:\d\d\.\d+)\]')
PROF = re.compile(r'\[profiler\] 10 s: frame ([\d.]+) ms \(([\d.]+) fps, 1 % low ([\d.]+) fps\), game thread ([\d.]+), '
                  r'render thread ([\d.]+), GPU ([\d.]+), present ([\d.]+) ms; limit: (.*)$')
DRAWS = re.compile(r'\[renut\] 10\.0 s: .*?; (\d+) draws')


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('log')
    ap.add_argument('--from', dest='start', type=float, default=0)
    ap.add_argument('--to', dest='end', type=float, default=1e9)
    a = ap.parse_args()
    t0 = None
    rows, draws = [], None
    for line in open(a.log, errors='replace'):
        m = TIME.match(line)
        if not m:
            continue
        t = datetime.datetime.strptime(m.group(1), '%Y-%m-%d %H:%M:%S.%f')
        t0 = t0 or t
        s = (t - t0).total_seconds()
        d = DRAWS.search(line)
        if d:
            draws = int(d.group(1))
        p = PROF.search(line)
        if p:
            v = [float(x) for x in p.groups()[:7]]
            rows.append((s, v, p.group(8).strip(), draws))
    print(f"{'t s':>6} {'fps':>6} {'1%low':>6} {'game':>6} {'render':>6} {'GPU':>6} {'draws':>6}  limit")
    for s, v, limit, d in rows:
        print(f'{s:6.0f} {v[1]:6.1f} {v[2]:6.1f} {v[3]:6.2f} {v[4]:6.2f} {v[5]:6.2f} {d or 0:6}  {limit}')
    win = [r for r in rows if a.start <= r[0] <= a.end]
    if win:
        n = len(win)
        avg = [sum(r[1][i] for r in win) / n for i in range(7)]
        print(f'average over {n} reports ({a.start:.0f}-{min(a.end, win[-1][0]):.0f} s): {avg[1]:.1f} fps, '
              f'1 % low {min(r[1][2] for r in win):.1f} (worst), game {avg[3]:.2f} ms, render {avg[4]:.2f} ms, '
              f'GPU {avg[5]:.2f} ms')


if __name__ == '__main__':
    main()
