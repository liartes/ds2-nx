#!/usr/bin/env python3
"""The post-codegen steps of the codegen flavour, in one place (docs/enhancements.md, "Build-time").

Run after EVERY codegen, by tools/codegen.ps1 and by the build itself: app/CMakeLists.txt appends this script to the
generated ds2_codegen command, because the PC build re-runs the generator on its own whenever an input changes (the
manifest, a toml, the xex, the generator binary) and that would otherwise drop the steps silently.

  - the flavour is read from app/codegen_flavor.toml (written by tools/codegen.ps1 -Flavor): "optimised" when it sets
    any codegen key, else "classic";
  - optimised: tools/pch_no_volatile.py + tools/loop_barriers.py (required together) and tools/direct_calls.py on both
    generated trees;
  - both: the localized native copies (tools/localize_native.py --list app/src/cpu/hot/localized.txt) and
    app/generated/codegen_flavor.txt (the build's name in the first "[enh]" log line).

  python tools/post_codegen.py
"""
import os
import re
import subprocess
import sys

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
APP = os.path.join(ROOT, 'app')
GEN = os.path.join(APP, 'generated')


def run(*args):
    result = subprocess.run([sys.executable, *args], cwd=ROOT)
    if result.returncode != 0:
        sys.exit(f'post_codegen: {" ".join(os.path.basename(a) for a in args[:1])} failed ({result.returncode})')


def tool(name):
    return os.path.join(ROOT, 'tools', name)


IMAGE = os.path.join(ROOT, 'out', 'default_image.bin')
PROMOTIONS = os.path.join(APP, 'indirect_promotions.txt')


def main():
    flavor_toml = open(os.path.join(APP, 'codegen_flavor.toml'), encoding='utf-8').read()
    optimised = re.search(r'^\s*[a-z_]+\s*=\s*true', flavor_toml, re.M) is not None
    flavor = 'optimised' if optimised else 'classic'
    # Dark Souls II has a single module (Default.xex -> generated/default); a guest DLL would add its tree here.
    trees = [tree for tree in ('default',) if os.path.isdir(os.path.join(GEN, tree))]
    if optimised:
        # ds2-nx 2026-10-17: the sequence of sa2-nx 1.0.2 (its tools/post_codegen.py; docs/cpu-rounds.md there).
        if not os.path.isfile(IMAGE):
            sys.exit('post_codegen: out/default_image.bin is missing (the image dump of the code generator): run '
                     'tools/codegen.ps1 -Flavor optimised once, it writes it (REXGLUE_DUMP_IMAGE)')
        run(tool('pch_no_volatile.py'), *[os.path.join(GEN, tree, 'ds2_pch.h') for tree in trees])
        os.environ.setdefault('REXSDK_DIR', os.path.join(ROOT, 'sdk'))
        # ds2-nx (2026-12-02): the passes below know the critical sections' exports by name.
        for tree in trees:
            run(tool('inline_critsec.py'), '--restore', '--gen', os.path.join(GEN, tree))
        # Indirect calls tagged by site, and the sites of app/indirect_promotions.txt (a PC census) as guarded direct
        # calls. Before direct_calls.py and BEFORE loop_barriers.py (a promoted call is no longer an indirect call).
        promote = ['--promote', PROMOTIONS] if os.path.isfile(PROMOTIONS) else []
        run(tool('indirect_calls.py'), '--gen', os.path.join(GEN, 'default'), *promote)
        # ds2-nx (2026-11-28): loop_barriers.py knows only the plain barrier: the written-loop form back first.
        for tree in trees:
            run(tool('ds2_loose_barriers.py'), '--restore', '--gen', os.path.join(GEN, tree))
        # REQUIRED with pch_no_volatile.py: without barriers GCC turns guest polling loops into infinite loops.
        run(tool('loop_barriers.py'), *[os.path.join(GEN, tree) for tree in trees])
        run(tool('pch_cold_traps.py'), *[os.path.join(GEN, tree, 'ds2_pch.h') for tree in trees])
        for tree in trees:
            # Undo and redo in one pass: a function hooked since the last run (a new native) must be called through
            # its hook again. --redo writes only the files that change, so the build does not recompile the others.
            run(tool('direct_calls.py'), '--redo', '--gen', os.path.join(GEN, tree))
        for tree in trees:
            # sasrt-nx's steps, after direct_calls.py (the flush-mode proofs depend on which callees are direct).
            run(tool('guest_cas.py'), '--gen', os.path.join(GEN, tree))
            run(tool('flush_mode_flow.py'), '--redo', '--gen', os.path.join(GEN, tree), '--image', IMAGE)
            run(tool('vec_byteswap.py'), '--gen', os.path.join(GEN, tree))
            run(tool('pch_neon_shuffles.py'), os.path.join(GEN, tree, 'ds2_pch.h'))
        # ro_constants before float_loads (it folds the integer form of a float load).
        run(tool('ro_constants.py'), '--gen', os.path.join(GEN, 'default'), '--image', IMAGE)
        for tree in trees:
            run(tool('float_loads.py'), '--gen', os.path.join(GEN, tree))
            run(tool('frame_traffic.py'), '--gen', os.path.join(GEN, tree))
            # The ctx registers of call-free loops as locals for the length of the loop.
            run(tool('loop_locals.py'), '--gen', os.path.join(GEN, tree))
    # The localized native copies exist only once the port has hot functions to localize (stage 9 of the guide).
    localized = os.path.join(APP, 'src', 'cpu', 'hot', 'localized.txt')
    if os.path.isfile(localized):
        run(tool('localize_native.py'), '--list', localized)
    if optimised:
        for tree in trees:
            # The ctx registers of leaf functions with loops as locals. Last: it renames registers.
            run(tool('leaf_locals.py'), '--gen', os.path.join(GEN, tree))
        for tree in trees:
            # ds2-nx (2026-11-28, renut_nx_ultimate_base port 380): the barriers of loops that write guest memory as
            # REX_LOOP_BARRIER_W, the barrier itself unless CMake DS2_LOOSE_BARRIERS (not exact).
            run(tool('ds2_loose_barriers.py'), '--gen', os.path.join(GEN, tree))
        for tree in trees:
            # ds2-nx (2026-12-01, lead 21a): blur-nx's exact lvlx + vspltw 0 pairs as one 4-byte load (the straddling
            # case kept), on its own (the base's other passes stay under DS2_BASE_PASSES).
            run(tool('vec_lvlx_splat.py'), '--gen', os.path.join(GEN, tree))
        for tree in trees:
            # ds2-nx (2026-12-02, lead 10): the uncontended critical sections inline.
            run(tool('inline_critsec.py'), '--gen', os.path.join(GEN, tree))
        # ds2-nx (2026-11-20): renut_nx_ultimate_base's post-codegen passes that are generic and exact (its
        # tools/post_codegen.py order, after leaf_locals; docs/ports-study-2026-11-20.md). Left out: inline_memcalls
        # (its game's memcpy / memset addresses), leaf_dead_stores, ro_constants_cfg, dead_ctx_defs, flush_hoist,
        # vmx_float_macros, stack_forward, reg_liveness and the proof-based ones (a later round).
        # Off by default since the console measure (out/console/c5 against c4, docs/linux-build.md): no gain on the
        # main thread (integer code), the mixer not lower, and fma_single changes bits. DS2_BASE_PASSES=1 runs them.
        for tree in (trees if os.environ.get('DS2_BASE_PASSES') == '1' else []):
            g = os.path.join(GEN, tree)
            for name in ('vperm_one_source.py', 'fp_sign_ops.py', 'single_floats.py', 'vec_unaligned_stores.py',
                         'vec_cvt_fixed.py', 'vec_prefetch_line.py', 'vec_shift_whole.py',
                         'fma_single.py', 'fnm_sign.py', 'vsel_neon.py'):
                run(tool(name), '--gen', g)
    # Round 7: the options added since round 6 are named too, so a console log tells the builds apart.
    extras = [name for key, name in (('non_volatile_as_local', 'non-volatile locals'), ('elide_lr_stores', 'no lr stores'),
                                     ('fp_moves_modeless', 'modeless fp moves'),
                                     ('non_argument_as_local', 'non-argument locals'),
                                     ('fp_mode_lookahead', 'fp mode lookahead'),
                                     ('fcti_inline', 'second round'))
              if re.search(r'^\s*' + key + r'\s*=\s*true', flavor_toml, re.M)]
    # Written only when it changes: the file is a CMake configure dependency (app/CMakeLists.txt), and rewriting it
    # made every build re-run CMake, rebuild the generator and run the codegen again (2026-10-07).
    text = f'{flavor} codegen' + (f' ({", ".join(extras)})' if extras else '')
    path = os.path.join(GEN, 'codegen_flavor.txt')
    try:
        old_text = open(path, encoding='utf-8').read()
    except OSError:
        old_text = None
    if old_text != text:
        with open(path, 'w', encoding='utf-8', newline='\n') as f:
            f.write(text)
    print(f'post_codegen: {flavor} codegen steps done')


if __name__ == '__main__':
    main()
