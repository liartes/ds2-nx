#!/usr/bin/env python3
"""The console's raw stack samples (logs/rex/samples.bin, switch_profile_raw; sdk/src/ui/switch_perf.cpp WriteRaw):
inclusive and self costs per thread, the main thread's call tree, and its long frames against the others.

ds2-nx (2026-11-23, the CPU study). The ELF must be the one the NRO was built from (image offsets are ELF addresses).

  python3 tools/linux/samples_report.py samples.bin --elf out/nx_rel/ds2 [--thread "Main XThread"] [--top 40]
          [--long-ms 40] [--from S] [--to S] [--folded out.txt] [--tree-depth 6] [--tree-min 1.0]

What it prints, per thread asked for (default: the main thread):
  - running and waiting shares (a sample whose pc sits on a system call is a wait);
  - self: the function each running sample's pc is in;
  - inclusive: every function on the running sample's chain (pc, lr when it is a frameless leaf's caller, the x29
    chain), counted once a sample: what a call costs with everything under it;
  - for the main thread, the frames from the game thread's Swap marks: the time a frame, how its samples split, and
    the functions whose inclusive share grows most in the long frames (over --long-ms) against the normal ones;
  - a call tree from the outermost frames (--tree-depth levels, branches over --tree-min % of the running samples).
--folded writes the running stacks in the folded form (outermost first, ';' between, a count) for flamegraph.pl or
speedscope.
"""
import argparse
import bisect
import collections
import os
import struct
import subprocess
import sys

NONE = 0xFFFFFFFF


def load_symbols(elf):
    # sysv format for the section: a weak thread-local variable is also class W, and its value (an offset in the TLS
    # block) falls inside the start of .text, where the hot-code ordering puts the hottest functions (2026-11-23:
    # spdlog's mdc context "was" 18 % of the render thread, DrawStateLocked).
    out = subprocess.run(['nm', '--format=sysv', '--defined-only', elf], capture_output=True, text=True,
                         check=True).stdout
    syms = []
    for line in out.splitlines():
        parts = [p.strip() for p in line.split('|')]
        if len(parts) < 7 or parts[2] not in ('t', 'T', 'w', 'W') or parts[3] == 'TLS' or parts[3] == 'OBJECT':
            continue
        if not parts[6].startswith('.text') and parts[6] not in ('.init', '.fini', '.crt0'):
            continue
        try:
            syms.append((int(parts[1], 16), parts[0]))
        except ValueError:
            continue
    syms.sort()
    return [a for a, _ in syms], [n for _, n in syms]


def demangle_all(names):
    try:
        out = subprocess.run(['c++filt'], input='\n'.join(names), capture_output=True, text=True).stdout.splitlines()
    except OSError:
        return {n: n for n in names}
    return dict(zip(names, out)) if len(out) == len(names) else {n: n for n in names}


class Text:
    """The ELF's loadable executable segments, to read the instruction before a scanned return address."""

    def __init__(self, elf):
        self.data = open(elf, 'rb').read()
        d = self.data
        if d[:4] != b'\x7fELF' or d[4] != 2:
            sys.exit('not an ELF64: %s' % elf)
        phoff, = struct.unpack_from('<Q', d, 0x20)
        phentsize, phnum = struct.unpack_from('<HH', d, 0x36)
        self.segs = []
        for i in range(phnum):
            ptype, flags, off, vaddr, _paddr, filesz, _memsz, _align = struct.unpack_from('<IIQQQQQQ', d, phoff + i * phentsize)
            if ptype == 1 and (flags & 1):  # PT_LOAD, executable
                self.segs.append((vaddr, vaddr + filesz, off))

    def insn(self, addr):
        for lo, hi, off in self.segs:
            if lo <= addr < hi - 3:
                return struct.unpack_from('<I', self.data, off + addr - lo)[0]
        return None


def bl_target(insn, at):
    """The target of a BL at 'at', or None."""
    if insn is None or (insn & 0xFC000000) != 0x94000000:
        return None
    imm = insn & 0x03FFFFFF
    if imm & 0x02000000:
        imm -= 0x04000000
    return at + imm * 4


def is_blr(insn):
    return insn is not None and (insn & 0xFFFFFC1F) == 0xD63F0000


class Symbols:
    def __init__(self, elf):
        self.addrs, self.names = load_symbols(elf)
        self.cache = {}
        self.text = Text(elf)
        self.start_cache = {}

    def start(self, off):
        """The start address of the function an offset is in."""
        r = self.start_cache.get(off)
        if r is None:
            i = bisect.bisect_right(self.addrs, off) - 1
            r = self.addrs[i] if i >= 0 else -1
            self.start_cache[off] = r
        return r

    def func(self, off):
        if off == NONE or off == 0:
            return None
        r = self.cache.get(off)
        if r is None:
            i = bisect.bisect_right(self.addrs, off) - 1
            r = self.names[i] if i >= 0 else '?'
            self.cache[off] = r
        return r


def read(path):
    """Yields (threads, marks, samples, seconds) per record; threads {slot: (name, cpu, prio, core, mask)}."""
    data = open(path, 'rb').read()
    if data[:4] != b'DS2S':
        sys.exit('not a samples.bin (no DS2S header)')
    _ver, freq, _base, _text_hi = struct.unpack_from('<IQQQ', data, 4)
    pos = 4 + 4 + 24
    records = []
    # 2026-11-25: a game closed while the profiler wrote its last record leaves it cut short (pr2-1125): the records
    # read whole are kept and the cut one is dropped, said on stderr.
    try:
        _read_records(data, pos, records)
    except struct.error:
        print('samples.bin: the last record is cut short (the game closed while it was written): dropped, %d kept'
              % len(records), file=sys.stderr)
    return freq, records


def _read_records(data, pos, records):
    while pos + 28 <= len(data):
        if data[pos:pos + 4] != b'IVAL':
            sys.exit('bad record at %d' % pos)
        nthr, nmarks, nsamp, now, secs = struct.unpack_from('<IIIQf', data, pos + 4)
        pos += 4 + 24
        threads = {}
        for _ in range(nthr):
            slot, _z, cpu, prio, core, mask = struct.unpack_from('<HHfiiQ', data, pos)
            name = data[pos + 24:pos + 56].split(b'\0')[0].decode('utf-8', 'replace')
            threads[slot] = (name, cpu, prio, core, mask)
            pos += 56
        marks = list(struct.unpack_from('<%dQ' % nmarks, data, pos))
        pos += 8 * nmarks
        samples = []
        for _ in range(nsamp):
            slot, n, flags, pc, lr, tick = struct.unpack_from('<HBBIIQ', data, pos)
            pos += 20
            frames = struct.unpack_from('<%dI' % n, data, pos)
            pos += 4 * n
            samples.append((slot, flags, pc, lr, tick, frames))
        records.append((threads, marks, samples, secs, now))


STATS = collections.Counter()


def scanned_chain(sym, pc, lr, frames):
    """A stack scan's candidates (sdk/src/ui/switch_perf.cpp ScanStack), validated: a return address is kept when the
    instruction before it is a BL to the function below it in the chain (or a BLR, an indirect call: kept when it is
    not in that same function). After 6 refused candidates in a row the next BL is taken anyway (a tail call or an
    inlined frame broke the match), and the sample counts as resynchronised."""
    out = []
    pf = sym.func(pc)
    if pf:
        out.append(pf)
    cur = sym.start(pc)
    if lr not in (NONE, 0):
        ins = sym.text.insn(lr - 4)
        t = bl_target(ins, lr - 4)
        if (t is not None and sym.start(t) == cur) or (is_blr(ins) and sym.start(lr) != cur):
            f = sym.func(lr)
            if f and f != pf:
                out.append(f)
                cur = sym.start(lr)
    refused = 0
    for r in frames:
        if r in (NONE, 0):
            continue
        ins = sym.text.insn(r - 4)
        t = bl_target(ins, r - 4)
        ok = (t is not None and sym.start(t) == cur) or (is_blr(ins) and sym.start(r) != cur)
        if not ok and refused >= 6 and t is not None:
            ok = True
            STATS['resync'] += 1
        if ok:
            f = sym.func(r)
            if f and (not out or out[-1] != f):
                out.append(f)
            cur = sym.start(r)
            refused = 0
            STATS['kept'] += 1
        else:
            refused += 1
            STATS['refused'] += 1
    return out


def chain(sym, pc, lr, frames, scanned=False):
    """Innermost first, the functions of one sample, without repeats of the same function next to each other."""
    if scanned:
        return scanned_chain(sym, pc, lr, frames)
    out = []
    pf = sym.func(pc)
    if pf:
        out.append(pf)
    f0 = sym.func(frames[0]) if frames else None
    lf = sym.func(lr)
    if lf and lf != pf and lf != f0:
        out.append(lf)
    for fr in frames:
        f = sym.func(fr)
        if f and (not out or out[-1] != f):
            out.append(f)
    return out


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument('samples')
    ap.add_argument('--elf', required=True)
    ap.add_argument('--thread', action='append', help='thread name prefix (repeatable; default "Main XThread")')
    ap.add_argument('--top', type=int, default=40)
    ap.add_argument('--long-ms', type=float, default=40.0)
    ap.add_argument('--from', dest='t_from', type=float, default=0.0, help='seconds from the first record')
    ap.add_argument('--to', dest='t_to', type=float, default=1e12)
    ap.add_argument('--folded')
    ap.add_argument('--tree-depth', type=int, default=8)
    ap.add_argument('--tree-min', type=float, default=1.0)
    ap.add_argument('--list-threads', action='store_true')
    ap.add_argument('--pcs', action='append', default=[],
                    help='a function (symbol): the running samples\' pcs inside it, the hottest first (repeatable; '
                         'ds2-nx 2026-12-01: where a hot function waits, e.g. a load that misses)')
    a = ap.parse_args()
    wanted = a.thread or ['Main XThread']

    freq, records = read(a.samples)
    sym = Symbols(a.elf)
    t0 = records[0][4] if records else 0
    t_lo = t0 + int(a.t_from * freq)
    t_hi = t0 + int(a.t_to * freq)

    names = {}
    cpu = collections.defaultdict(list)
    marks = []
    per_slot = collections.defaultdict(list)
    for threads, mk, samples, secs, now in records:
        for slot, (name, c, prio, core, mask) in threads.items():
            names[slot] = name
            if t_lo <= now <= t_hi + int(10 * freq):
                cpu[slot].append(c)
        marks.extend(m for m in mk if t_lo <= m <= t_hi)
        for s in samples:
            if t_lo <= s[4] <= t_hi:
                per_slot[s[0]].append(s)
    marks.sort()
    dem = {}

    def d(n):
        if n not in dem:
            dem.update(demangle_all([n]))
        return dem[n]

    if a.list_threads:
        for slot, ss in sorted(per_slot.items(), key=lambda kv: -len(kv[1])):
            c = cpu.get(slot, [0])
            print('%5d samples  slot %3d  %-32s  CPU %.1f %% of a core (mean)' % (len(ss), slot, names.get(slot, '?'),
                                                                            sum(c) / max(1, len(c))))
        return

    span = (max(s[4] for ss in per_slot.values() for s in ss) - min(s[4] for ss in per_slot.values() for s in ss)) / freq \
        if per_slot else 0
    print('%d records, %.0f s of samples, %d frame marks' % (len(records), span, len(marks)))
    folded = collections.Counter()
    for prefix in wanted:
        slots = [sl for sl, n in names.items() if n.startswith(prefix)]
        ss = [s for sl in slots for s in per_slot.get(sl, [])]
        if not ss:
            print('\n=== "%s": no samples' % prefix)
            continue
        ss.sort(key=lambda s: s[4])
        running = [s for s in ss if not (s[1] & 1)]
        c = [x for sl in slots for x in cpu.get(sl, [])]
        print('\n=== "%s" (%d thread(s)): %d samples, %.0f %% running, %.0f %% in a system call; CPU %.1f %% of a core '
              '(mean of the reports)' % (prefix, len(slots), len(ss), 100.0 * len(running) / len(ss),
                                         100.0 * (len(ss) - len(running)) / len(ss), sum(c) / max(1, len(c))))
        for fname in a.pcs:
            pcs = collections.Counter(s[2] for s in running if sym.func(s[2]) == fname)
            tot = sum(pcs.values())
            print('\n--- pcs in %s: %d running samples (%.1f %% of the thread\'s)' %
                  (fname, tot, 100.0 * tot / max(1, len(running))))
            for pc, n in pcs.most_common(16):
                print('  %08x  %5d  %5.1f %%' % (pc, n, 100.0 * n / max(1, tot)))
        selfc = collections.Counter()
        incl = collections.Counter()
        chains = []
        for s in running:
            ch = chain(sym, s[2], s[3], s[5], bool(s[1] & 2))
            chains.append((s, ch))
            if ch:
                selfc[ch[0]] += 1
            for f in set(ch):
                incl[f] += 1
            folded[';'.join(reversed(ch))] += 1
        n = max(1, len(running))
        print('  -- self (running samples):')
        for f, k in selfc.most_common(a.top):
            print('    %5.1f %%  %6d  %s' % (100.0 * k / n, k, d(f)))
        print('  -- inclusive (running samples with the function anywhere on the chain):')
        for f, k in incl.most_common(a.top):
            print('    %5.1f %%  %6d  %s' % (100.0 * k / n, k, d(f)))
        # Waits: the innermost guest function above the system call.
        waits = collections.Counter()
        for s in ss:
            if s[1] & 1:
                ch = chain(sym, s[2], s[3], s[5], bool(s[1] & 2))
                g = next((f for f in ch if f.startswith('sub_')), ch[0] if ch else '?')
                waits[g] += 1
        if waits:
            print('  -- waits (innermost guest function above the system call, share of all samples):')
            for f, k in waits.most_common(15):
                print('    %5.1f %%  %6d  %s' % (100.0 * k / len(ss), k, d(f)))

        # The frames.
        if prefix.startswith('Main') and len(marks) > 10:
            frames = []  # (start, end, ms, samples)
            idx = 0
            ticks_all = [s[4] for s in ss]
            for i in range(1, len(marks)):
                a0, a1 = marks[i - 1], marks[i]
                lst = []
                while idx < len(chains) and chains[idx][0][4] < a0:
                    idx += 1
                j = idx
                while j < len(chains) and chains[j][0][4] < a1:
                    lst.append(chains[j][1])
                    j += 1
                allc = bisect.bisect_left(ticks_all, a1) - bisect.bisect_left(ticks_all, a0)
                frames.append((a0, a1, (a1 - a0) * 1000.0 / freq, lst, allc))
            longf = [f for f in frames if f[2] > a.long_ms]
            normf = [f for f in frames if f[2] <= a.long_ms]
            ms = sorted(f[2] for f in frames)
            pct = lambda p: ms[min(len(ms) - 1, int(p * len(ms)))]
            print('  -- frames (Swap to Swap): %d; median %.1f ms, 95 %% %.1f, 99 %% %.1f, max %.1f; %d over %.0f ms '
                  '(%.1f %%)' % (len(frames), pct(0.5), pct(0.95), pct(0.99), ms[-1], len(longf), a.long_ms,
                                 100.0 * len(longf) / max(1, len(frames))))
            if longf and normf:
                def rate(fs):
                    tot = collections.Counter()
                    run = sum(len(f[3]) for f in fs)
                    allc = sum(f[4] for f in fs)
                    for f in fs:
                        for ch in f[3]:
                            for fn in set(ch):
                                tot[fn] += 1
                    return tot, run / len(fs), allc / len(fs)
                lt, lrun, lall = rate(longf)
                nt, nrun, nall = rate(normf)
                print('     running samples a frame: long %.1f (of %.1f), normal %.1f (of %.1f); 1 sample = ~1 ms'
                      % (lrun, lall, nrun, nall))
                diff = []
                for fn in set(lt) | set(nt):
                    dl = lt[fn] / len(longf)
                    dn = nt[fn] / len(normf)
                    diff.append((dl - dn, dl, dn, fn))
                diff.sort(reverse=True)
                print('     functions with the most more samples a frame in the long frames (inclusive):')
                print('        +extra   long  normal')
                for dx, dl, dn, fn in diff[:a.top]:
                    print('      %+7.2f %6.2f %7.2f  %s' % (dx, dl, dn, d(fn)))
                # The longest frames one by one: their own top inclusive functions.
                print('     the ten longest frames:')
                for f in sorted(longf, key=lambda f: -f[2])[:10]:
                    cc = collections.Counter()
                    for ch in f[3]:
                        for fn in set(ch):
                            cc[fn] += 1
                    top = ', '.join('%s %d' % (d(fn)[:40], k) for fn, k in cc.most_common(6))
                    print('      %7.1f ms at %7.1f s: %d running / %d samples: %s'
                          % (f[2], (f[0] - t0) / freq, len(f[3]), f[4], top))

        # A call tree from the outermost frames.
        if a.tree_depth > 0:
            print('  -- call tree (outermost first; share of the running samples, inclusive):')
            tree = {}
            for _s, ch in chains:
                node = tree
                for fn in list(reversed(ch))[:a.tree_depth]:
                    e = node.setdefault(fn, [0, {}])
                    e[0] += 1
                    node = e[1]

            def walk(node, depth):
                for fn, (k, kids) in sorted(node.items(), key=lambda kv: -kv[1][0]):
                    share = 100.0 * k / n
                    if share < a.tree_min:
                        continue
                    print('    %s%5.1f %%  %s' % ('  ' * depth, share, d(fn)[:90]))
                    walk(kids, depth + 1)
            walk(tree, 0)
    if STATS:
        print('\nscanned frames: %d kept, %d refused, %d resynchronised' % (STATS['kept'], STATS['refused'],
                                                                         STATS['resync']))
    if a.folded:
        with open(a.folded, 'w') as f:
            for k, v in folded.most_common():
                f.write('%s %d\n' % (k, v))
        print('\nfolded stacks: %s (%d)' % (a.folded, len(folded)))


if __name__ == '__main__':
    main()
