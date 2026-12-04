#!/usr/bin/env python3
"""The profiler's hang dumps (logs/rex/rex_hang.log, sdk/src/ui/switch_perf.cpp DumpHang) with function names.

ds2-nx (2026-11-24): when no frame has been presented for switch_hang_watch_s seconds, the profiler samples every thread
16 times (pc, lr, a scan of its stack for return addresses into the image). This names them with the build's ELF:

    tools/linux/hang_report.py rex_hang.log out/nx_fin/ds2.elf [--log ds2_0NN.log] [--all]

Per thread (the busiest first): its CPU over the dump, the functions its pc was in (count of samples), then the
stack of the first sample (innermost first, only the frames whose call fits the function below: the scan also finds
stale return addresses). With --log, the game log's "Guest memory arena mapped" line gives the guest base, and the
registers of the threads that ran are shown as guest addresses where they fall in the arena. --all lists the idle
threads' stacks too (what they wait on).
"""

import argparse
import collections
import os
import re
import sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import samples_report as sr  # noqa: E402


def frames_kept(sym, pc_func, frames):
    """The scanned return addresses whose call (BL target) lands in the function below them; BLRs are kept."""
    kept = []
    below = pc_func
    for off in frames:
        insn = sym.text.insn(off - 4)
        target = sr.bl_target(insn, off - 4)
        name = sym.func(off)
        if target is not None:
            if below is not None and sym.start(target) != sym.start_of_name(below):
                continue
        elif not sr.is_blr(insn):
            continue
        kept.append(name)
        below = name
    return kept


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument('hang_log')
    ap.add_argument('elf')
    ap.add_argument('--log', help='the game log (ds2_0NN.log) for the guest arena base')
    ap.add_argument('--all', action='store_true', help='also the threads that used no CPU')
    a = ap.parse_args()

    sym = sr.Symbols(a.elf)
    starts = {}
    for addr, name in zip(sym.addrs, sym.names):
        starts.setdefault(name, addr)
    sym.start_of_name = lambda name: starts.get(name, -1)
    names = sr.demangle_all(list(set(sym.names)))

    guest_base = None
    if a.log:
        for line in open(a.log, errors='replace'):
            m = re.search(r'Guest memory arena mapped: virtual base 0x([0-9A-Fa-f]+)', line)
            if m:
                guest_base = int(m.group(1), 16)
                break

    def off_of(text):
        m = re.match(r'image\+0x([0-9a-f]+)', text)
        return int(m.group(1), 16) if m else None

    def show(name):
        return names.get(name, name) if name else '?'

    dump = None
    threads = []
    cur = None
    for line in open(a.hang_log, errors='replace'):
        line = line.rstrip('\n')
        if line.startswith('===='):
            if dump is not None:
                yield_dump(dump, threads, sym, show, guest_base, a.all)
            dump, threads, cur = line, [], None
            continue
        m = re.match(r'-- thread (\d+) "(.*)": CPU ([\d.]+)% \| (.*)', line)
        if m:
            cur = {'tid': m.group(1), 'name': m.group(2), 'cpu': float(m.group(3)), 'info': m.group(4),
                   'samples': [], 'regs': None}
            threads.append(cur)
            continue
        m = re.match(r'\s+s\d+ pc (\S+) lr (\S+) sp \S+ fp \S+(.*?)\| stack(.*)', line)
        if m and cur is not None:
            frames = [int(x, 16) for x in m.group(4).split()]
            cur['samples'].append((m.group(1), m.group(2), 'system call' in m.group(3), frames))
            continue
        if line.strip().startswith('regs (s0):') and cur is not None:
            cur['regs'] = dict(kv.split('=') for kv in line.split(':', 1)[1].split())
    if dump is not None:
        yield_dump(dump, threads, sym, show, guest_base, a.all)


def yield_dump(header, threads, sym, show, guest_base, show_all):
    print(header)
    for t in threads:
        if t['cpu'] < 1.0 and not show_all:
            continue
        print('\n-- "%s" (%s): CPU %.1f %% | %s' % (t['name'], t['tid'], t['cpu'], t['info']))
        pcs = collections.Counter()
        for pc, _lr, in_svc, _frames in t['samples']:
            off = re.match(r'image\+0x([0-9a-f]+)', pc)
            name = sym.func(int(off.group(1), 16)) if off else pc
            pcs[(show(name), in_svc)] += 1
        for (name, in_svc), n in pcs.most_common(8):
            print('   %2d x pc in %s%s' % (n, name, ' (system call)' if in_svc else ''))
        lrs = collections.Counter()
        for _pc, lr, _s, _f in t['samples']:
            off = re.match(r'image\+0x([0-9a-f]+)', lr)
            lrs[show(sym.func(int(off.group(1), 16))) if off else lr] += 1
        print('   lr: ' + ', '.join('%s x%d' % (k, n) for k, n in lrs.most_common(4)))
        if t['samples']:
            pc0 = re.match(r'image\+0x([0-9a-f]+)', t['samples'][0][0])
            pc_func = sym.func(int(pc0.group(1), 16)) if pc0 else None
            kept = frames_kept(sym, pc_func, t['samples'][0][3])
            print('   stack (s0, innermost first):')
            for name in kept[:30]:
                print('      ' + show(name))
            if not kept:  # nothing passed the call check: the raw scan, consecutive repeats folded
                raw = []
                for off in t['samples'][0][3]:
                    name = show(sym.func(off))
                    if not raw or raw[-1] != name:
                        raw.append(name)
                for name in raw[:30]:
                    print('      (scan) ' + name)
            # Do all samples share the same stack? (A loop in one function, or a walk through several.)
            sets = collections.Counter(tuple(s[3][:8]) for s in t['samples'])
            print('   distinct stacks (first 8 frames): %d of %d samples' % (len(sets), len(t['samples'])))
        if t['regs']:
            regs = t['regs']
            out = []
            for k in ['x%d' % i for i in range(29)] + ['fp', 'lr', 'sp']:
                v = int(regs.get(k, '0'), 16)
                if guest_base is not None and guest_base <= v < guest_base + (1 << 32):
                    out.append('%s=guest:%08X' % (k, v - guest_base))
                else:
                    out.append('%s=%x' % (k, v))
            print('   regs: ' + ' '.join(out))
    print()


if __name__ == '__main__':
    main()
