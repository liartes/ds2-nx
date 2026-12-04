# ds2-nx (2026-12-01). Inlines localized leaf helpers (tools/localize_native.py copies, no calls, one return at the end) into a localized
# caller: each "{ ctx.X = l_X; ... __imp__sub_H(ctx, base); l_X = ctx.X; ... }" sync block becomes the helper's body in
# its own scope, the registers shared through the caller's l_ locals. Registers the helper mentions that the caller
# has no local for are loaded from ctx before and written back after, as the call would have left them.
import re, sys  # usage: localize_inline.py <caller copy> <out> <helper copy>...
caller_path, out_path, helper_paths = sys.argv[1], sys.argv[2], sys.argv[3:]
DECL = re.compile(r'^\s+(PPC\w+Register) l_(\w+) = ctx\.\w+;$')
def parse(path):
    t = open(path).read().split('\n')
    regs = {}
    body = []
    state = 0
    for l in t:
        m = DECL.match(l)
        if state == 0 and m: regs[m[2]] = m[1]; continue
        if l.startswith('#define DS2_SYNC'): state = 1; continue
        if l.startswith('#undef DS2_SYNC'): state = 2; continue
        if state == 1: body.append(l)
    return regs, body
caller = open(caller_path).read()
caller_regs, _ = parse(caller_path)
for hp in helper_paths:
    name = re.search(r'n_([0-9A-F]+)\.h', hp)[1]
    regs, body = parse(hp)
    code = []
    for l in body:
        s = l.strip()
        if s in ('REX_FUNC_PROLOGUE();', 'DS2_SYNC_OUT();'): continue
        if s == '{ DS2_SYNC_OUT(); return; }': continue
        if 'return;' in s or 'DS2_SYNC' in s or '(ctx, base)' in s or 'REX_CALL_INDIRECT' in s:
            sys.exit(f'{name}: not a plain leaf ({s})')
        code.append('\t' + l)
    extra = [r for r in regs if r not in caller_regs]
    pre = ''.join(f'\t{regs[r]} l_{r} = ctx.{r};\n' for r in extra)
    post = ''.join(f'\tctx.{r} = l_{r};\n' for r in extra)
    block = '{ // inlined sub_' + name + ' (localized)\n' + pre + '\n'.join(code) + '\n' + post + '\t}'
    pat = re.compile(r'\{ (?:ctx\.\w+ = l_\w+; )*__imp__sub_' + name + r'\(ctx, base\);(?: l_\w+ = ctx\.\w+;)* \}')
    caller, n = pat.subn(lambda m: block, caller)
    print(f'sub_{name}: {n} call(s) inlined, {len(extra)} register(s) not in the caller')
    caller = caller.replace(f'REX_EXTERN(__imp__sub_{name});\n', '')
left = re.findall(r'__imp__sub_\w+\(ctx, base\)|REX_CALL_INDIRECT', caller)
print('calls left:', left)
open(out_path, 'w').write(caller)
