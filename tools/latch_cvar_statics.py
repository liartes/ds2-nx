#!/usr/bin/env python3
"""ds2-nx (2026-12-01, lead 21c; renut_nx_ultimate_base port 459's sweep): every one-line
    static const bool|int32_t|int|uint32_t X = REXCVAR_GET(key);
of app/src and sdk/src becomes a constant-initialised atomic latch read relaxed (sdk/include/rex/latched_switch.h):
    static std::atomic<int8_t> X_latch_{0}; const bool X = rex::LatchedFlag(X_latch_, []() __attribute__((noinline, cold)) { ... });
The thread-safe static (this tree builds with them) cost a load-acquire of its guard and a branch at every call; the
latch is a plain load. Exact: the key is read once as before (two threads at the first call both read it and store
the same value). Idempotent; --check counts only.
  python3 tools/latch_cvar_statics.py [--check]
"""
import os, re, sys
ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
LINE = re.compile(r'^(?P<ind>\s*)static const (?P<t>bool|int32_t|int|uint32_t) (?P<n>\w+) = REXCVAR_GET\((?P<k>\w+)\);(?P<tail>\s*(//.*)?)$')
INC = '#include <rex/latched_switch.h>'
check = '--check' in sys.argv
files = sites = 0
for top in ('app/src', 'sdk/src'):
    for d, _, fs in os.walk(os.path.join(ROOT, top)):
        for fn in fs:
            if not fn.endswith(('.cpp', '.h', '.inc')):
                continue
            p = os.path.join(d, fn)
            text = open(p, encoding='utf-8').read()
            out, n = [], 0
            for l in text.split('\n'):
                m = LINE.match(l)
                if not m:
                    out.append(l)
                    continue
                n += 1
                ind, t, name, key, tail = m['ind'], m['t'], m['n'], m['k'], m['tail'] or ''
                if t == 'bool':
                    out.append(f'{ind}static std::atomic<int8_t> {name}_latch_{{0}};')
                    out.append(f'{ind}const bool {name} = rex::LatchedFlag({name}_latch_, []() __attribute__((noinline, cold)) {{ return bool(REXCVAR_GET({key})); }});{tail}')
                else:
                    out.append(f'{ind}static std::atomic<int64_t> {name}_latch_{{std::numeric_limits<int64_t>::min()}};')
                    out.append(f'{ind}const {t} {name} = {t}(rex::LatchedInt({name}_latch_, []() __attribute__((noinline, cold)) {{ return int32_t(REXCVAR_GET({key})); }}));{tail}')
            if not n:
                continue
            files += 1
            sites += n
            if check:
                continue
            new = '\n'.join(out)
            if INC not in new:
                lines = new.split('\n')
                last = max(i for i, l in enumerate(lines) if l.startswith('#include'))
                lines.insert(last + 1, INC)
                new = '\n'.join(lines)
            open(p, 'w', encoding='utf-8', newline='\n').write(new)
print(f'latch_cvar_statics{" (check only)" if check else ""}: {sites} statics latched in {files} files')
