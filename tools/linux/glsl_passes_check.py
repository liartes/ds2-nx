"""ds2-nx (2026-11-20): checks the console chain's GLSL passes (app/src/shader_install/ds2_glsl_passes.cpp) against
tools/deko3d_glsl_opt.py's: the script's passes in Appliquer's order, after the chain's PassesPixel, on the chain's raw
GLSL, compared byte for byte with the PC tool's GLSL.

  DS2_CHAIN_PASSES=0 out/pc/ds2_shader_chain out/renut_shader_dump out/chain_raw --no-uam
  out/pc/ds2_shader_chain out/renut_shader_dump out/chain_new --no-uam
  python3 tools/linux/glsl_passes_check.py tools out/chain_raw/glsl out/chain_new/glsl [<an older tool's glsl/>]

The last folder, when given, counts the shaders whose GLSL changed since then. alphamask: the console's name for the
alpha function (g_UboShared_1.v[34].w), the PC package's g_UboShared.v[34u].w."""
import os, sys
sys.path.insert(0, sys.argv[1])
import deko3d_glsl_opt as o

MOT = 'g_UboShared_1.v[34].w'

def passes_pixel(g):
    debut = g.find('\nvoid main()')
    if debut < 0:
        return g
    decl = ''
    if g.find(MOT, debut) >= 0 and 'SPIRV_CROSS_CONSTANT_ID_903' not in g:
        g = g[:debut] + g[debut:].replace(MOT, 'DK_ALPHA_FUNC')
        decl += ('#ifndef SPIRV_CROSS_CONSTANT_ID_903\n#define SPIRV_CROSS_CONSTANT_ID_903 0u\n#endif\n'
                 'const uint g_banjoAlphaFunc = SPIRV_CROSS_CONSTANT_ID_903;\n'
                 '#define DK_ALPHA_FUNC ((g_banjoAlphaFunc != 0u) ? (g_banjoAlphaFunc - 1u) : g_UboShared_1.v[34].w)\n')
    if 'discard' in g and 'gl_FragDepth' not in g and 'SPIRV_CROSS_CONSTANT_ID_909' not in g:
        decl += ('#ifndef SPIRV_CROSS_CONSTANT_ID_909\n#define SPIRV_CROSS_CONSTANT_ID_909 0u\n#define DK_EARLY_Z 0\n'
                 '#else\n#define DK_EARLY_Z 1\n#endif\n#if DK_EARLY_Z\nlayout(early_fragment_tests) in;\n#endif\n')
    if decl:
        g = g[:debut + 1] + decl + g[debut + 1:]
    return g

def alphamask(t):
    return o.pass_alphamask(t).replace('dk_alpha_pass(g_UboShared.v[34u].w,', 'dk_alpha_pass(g_UboShared_1.v[34].w,')

def ref(g, vert):
    seq = ([o.pass_vszero, o.pass_vsout] if vert else [o.pass_pszero]) + [o.pass_pred, o.pass_bool01, o.pass_sel]
    seq += [] if vert else [alphamask]
    seq += [o.pass_ifmerge, o.pass_dowhile, o.pass_selsame, o.pass_deadcomp, o.pass_guardsel]
    seq += [] if vert else [o.pass_txq, o.pass_earlykill, o.pass_facesign]
    for f in seq:
        g = f(g)
    return g

raw, tool = sys.argv[2], sys.argv[3]
prev = sys.argv[4] if len(sys.argv) > 4 else None
same = diff = changed = 0
bad = []
for name in sorted(os.listdir(raw)):
    g = open(os.path.join(raw, name)).read()
    vert = name.startswith('vs_')
    if not vert:
        g = passes_pixel(g)
    r = ref(g, vert)
    t = open(os.path.join(tool, name)).read()
    if r == t:
        same += 1
    else:
        diff += 1
        bad.append(name)
    if prev and open(os.path.join(prev, name)).read() != t:
        changed += 1
print(f'same {same}, different {diff}, changed since the previous {changed}')
for n in bad[:20]:
    print('  ', n)
