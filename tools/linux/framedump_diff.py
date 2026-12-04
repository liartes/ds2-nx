#!/usr/bin/env python3
"""Frame dump comparison (ds2-nx, 2026-11-22): what the game asked Renut's renderer to draw, frame against frame.

    framedump_diff.py DUMP_DIR [--show N] [--filter TEXT]

DUMP_DIR holds frames.txt and constants.txt from the console (dumps/<number>/, render/ds2_framedump.h). Each frame
is a list of events (D draw, C clear, R resolve). The frames of a still scene should ask for the same work: this lines
them up by their event signature (kind, shaders, targets) and prints
  - the events each frame has that the others do not (work the game adds or drops from one frame to the next),
  - for the events every frame has, the fields that change (textures, constants, states), with the pattern over the
    frames (A B A B: something alternates), and for changed constants the registers that differ.
"""
import argparse
import collections
import difflib
import os
import re
import sys


def parse_frames(path):
    frames = []
    for line in open(path, encoding='utf-8', errors='replace'):
        line = line.rstrip('\n')
        if line.startswith('F '):
            parts = line.split()
            frames.append({'frame': int(parts[1]), 'events': []})
        elif frames and line:
            frames[-1]['events'].append(line)
    return frames


def fields(event):
    """kind, the signature (what the event is) and its other fields (what it uses)."""
    parts = event.split()
    kind = parts[0]
    if kind == 'D':
        # D <ord> vs X ps Y [nops] prim P n N inst I c0=.. z=.. dc .. st .. bl .. cm .. a2c .. tR=.. sc .. vc .. pc ..
        kv = collections.OrderedDict()
        i = 2
        while i < len(parts):
            p = parts[i]
            if '=' in p:
                k, v = p.split('=', 1)
                kv[k] = v
                i += 1
            elif i + 1 < len(parts) and p in ('vs', 'ps', 'prim', 'n', 'inst', 'dc', 'st', 'bl', 'cm', 'a2c', 'sc',
                                               'vc', 'pc'):
                kv[p] = parts[i + 1]
                i += 2
            else:
                kv[p] = ''
                i += 1
        targets = ' '.join('%s=%s' % (k, kv[k].split(':s')[0].split(':g')[0]) for k in ('c0', 'c1', 'c2', 'c3', 'z') if k in kv)
        sig = 'D vs %s ps %s %s' % (kv.get('vs'), kv.get('ps'), targets)
        return kind, sig, kv
    if kind == 'R':
        return kind, ' '.join(parts[:6]), {'all': event}
    return kind, ' '.join(parts[:2]), {'all': event}


def parse_constants(path):
    table = {}
    if not os.path.exists(path):
        return table
    for line in open(path, encoding='utf-8', errors='replace'):
        line = line.rstrip('\n')
        if len(line) < 16:
            continue
        regs = {}
        for item in line[16:].split():
            k, v = item.split('=', 1)
            regs[k] = v
        table[line[:16]] = regs
    return table


def pattern(values):
    letters = {}
    out = []
    for v in values:
        if v not in letters:
            letters[v] = chr(ord('A') + len(letters)) if len(letters) < 26 else '?'
        out.append(letters[v])
    return ''.join(out)


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('dump')
    ap.add_argument('--show', type=int, default=40)
    ap.add_argument('--filter', default=None, help='only events whose text contains this')
    args = ap.parse_args()
    frames = parse_frames(os.path.join(args.dump, 'frames.txt'))
    consts = parse_constants(os.path.join(args.dump, 'constants.txt'))
    if not frames:
        sys.exit('no frames')
    print('%d frames (%s), events: %s' % (len(frames), ', '.join(str(f['frame']) for f in frames),
                                          ' '.join(str(len(f['events'])) for f in frames)))
    parsed = [[fields(e) for e in f['events'] if not args.filter or args.filter in e] for f in frames]
    sigs = [[p[1] for p in frame] for frame in parsed]

    # Line every frame up with the first one; events of a frame missing from it (and the reverse) are listed.
    ref = sigs[0]
    aligned = []  # per frame: {ref index: event index}
    for k, s in enumerate(sigs):
        m = difflib.SequenceMatcher(a=ref, b=s, autojunk=False)
        mapping = {}
        extra, missing = [], []
        for tag, i1, i2, j1, j2 in m.get_opcodes():
            if tag == 'equal':
                for d in range(i2 - i1):
                    mapping[i1 + d] = j1 + d
            else:
                missing += list(range(i1, i2))
                extra += list(range(j1, j2))
        aligned.append(mapping)
        if k and (extra or missing):
            print('\nframe %d against frame %d: %d events not in the first, %d of the first missing' %
                  (frames[k]['frame'], frames[0]['frame'], len(extra), len(missing)))
            for j in extra[:args.show]:
                print('  + [%d] %s' % (j, frames[k]['events'][j][:220]))
            for i in missing[:args.show]:
                print('  - [%d] %s' % (i, frames[0]['events'][i][:220]))

    # The events every frame has: the fields that change.
    common = [i for i in range(len(ref)) if all(i in a for a in aligned)]
    print('\n%d events in every frame; those whose inputs change from frame to frame:' % len(common))
    shown = 0
    by_kind = collections.Counter()
    for i in common:
        kinds = [parsed[k][aligned[k][i]][2] for k in range(len(frames))]
        keys = set()
        for kv in kinds:
            keys.update(kv.keys())
        changed = []
        for key in keys:
            values = [kv.get(key, '') for kv in kinds]
            if len(set(values)) > 1 and key not in ('vc',):
                changed.append((key, values))
        vc_values = [kv.get('vc', '') for kv in kinds]
        if not changed:
            continue
        by_kind[tuple(sorted(c[0] for c in changed))] += 1
        if shown >= args.show:
            continue
        shown += 1
        print('\n[%d] %s' % (i, ref[i]))
        for key, values in sorted(changed):
            print('   %-4s %s  %s' % (key, pattern(values), ' '.join(v[:40] for v in dict.fromkeys(values))))
            if key == 'pc':
                hashes = list(dict.fromkeys(values))
                base = consts.get(hashes[0], {})
                for h in hashes[1:]:
                    other = consts.get(h, {})
                    diff = [r for r in sorted(set(base) | set(other), key=lambda r: int(r[1:]))
                            if base.get(r) != other.get(r)]
                    for r in diff[:12]:
                        print('        %s: %s -> %s' % (r, base.get(r), other.get(r)))
        if len(set(vc_values)) > 1:
            print('   vc   %s (vertex constants)' % pattern(vc_values))
    print('\nchanged fields, by kind of change (events):')
    for k, n in by_kind.most_common(20):
        print('  %5d  %s' % (n, ' '.join(k)))


if __name__ == '__main__':
    main()
