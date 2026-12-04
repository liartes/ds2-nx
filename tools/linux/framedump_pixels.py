#!/usr/bin/env python3
"""Frame dump, second level (ds2-nx, 2026-11-22): the read backs of every resolve of the recorded frames, compared.

    framedump_pixels.py DUMP_DIR [--out DIR] [--png all|changed|none] [--threshold T]

DUMP_DIR is dumps/<number>/ from the console (frames.txt, px/pixels.txt and the raw files; render/ds2_framedump.h,
ds2_framedump_pixels). Each resolve of a frame is matched with the same resolve of the other frames (source target,
destination texture, rect, and its rank among those in the frame). For each, every frame is compared with the median of
all frames: the pixels that differ by more than the threshold (in the decoded values; 0..1 for unorm), per frame. A still
scene gives zeros except where something really changes from frame to frame (the flame's light, animated meshes), so the
first resolve, in frame order, whose pixels flip in the area of a flicker says which pass makes it.

Writes report.txt and, per resolve, a PNG strip of the frames (top) and of their difference to the median (bottom,
amplified) into --out (default DUMP_DIR/pxview). Needs numpy and Pillow (PYTHONPATH as for flicker_score.py).
"""
import argparse
import collections
import os
import re
import sys

import numpy as np

HERE = os.path.dirname(os.path.abspath(__file__))
PLUME_TYPES = os.path.join(HERE, '..', '..', 'app', 'thirdparty', 'plume', 'plume_render_interface_types.h')


def plume_formats():
    text = open(PLUME_TYPES, encoding='utf-8').read()
    body = text[text.index('enum class RenderFormat'):]
    body = body[body.index('{') + 1:body.index('};')]
    names = []
    for line in body.splitlines():
        line = line.split('//')[0].strip().rstrip(',')
        if line:
            names.append(line.split('=')[0].strip())
    return names


def unpack_float(bits, mant_bits, exp_bits):
    exp = (bits >> mant_bits) & ((1 << exp_bits) - 1)
    mant = bits & ((1 << mant_bits) - 1)
    bias = (1 << (exp_bits - 1)) - 1
    out = np.where(exp == 0, mant / float(1 << mant_bits) * 2.0 ** (1 - bias),
                   (1 + mant / float(1 << mant_bits)) * 2.0 ** (exp.astype(np.float64) - bias))
    return out.astype(np.float32)


def decode(raw, name, w, h, row_bytes, kind=-1):
    """The texels as float32 (h, w, channels), and whether they are depth. kind: the read back's layout (0 float4,
    1 float, 2 RGBA8: framedump_readback_cs); -1 = the host format's own bytes."""
    rows = np.frombuffer(raw, dtype=np.uint8)[:row_bytes * h].reshape(h, row_bytes)
    if kind == 0:
        return rows[:, :w * 16].copy().view(np.float32).reshape(h, w, 4), False
    if kind == 1:
        return rows[:, :w * 4].copy().view(np.float32).reshape(h, w, 1), True
    if kind == 2:
        return rows[:, :w * 4].reshape(h, w, 4).astype(np.float32) / 255.0, False
    def view(dtype, per_texel):
        size = np.dtype(dtype).itemsize * per_texel
        return rows[:, :w * size].copy().view(dtype).reshape(h, w, per_texel)
    if name in ('R8G8B8A8_UNORM', 'R8G8B8A8_TYPELESS', 'R8G8B8A8_UINT'):
        return view(np.uint8, 4).astype(np.float32) / 255.0, False
    if name == 'B8G8R8A8_UNORM':
        v = view(np.uint8, 4).astype(np.float32) / 255.0
        return v[:, :, [2, 1, 0, 3]], False
    if name in ('R16G16B16A16_FLOAT',):
        return view(np.float16, 4).astype(np.float32), False
    if name in ('R16G16_FLOAT',):
        return view(np.float16, 2).astype(np.float32), False
    if name in ('R16G16B16A16_UNORM',):
        return view(np.uint16, 4).astype(np.float32) / 65535.0, False
    if name in ('R32_FLOAT', 'D32_FLOAT'):
        return view(np.float32, 1), name.startswith('D')
    if name in ('R32G32_FLOAT',):
        return view(np.float32, 2), False
    if name == 'D32_FLOAT_S8_UINT':
        v = view(np.uint32, 2)
        return v[:, :, :1].copy().view(np.float32), True
    if name in ('D24_UNORM_S8_UINT',):
        v = view(np.uint32, 1)
        return ((v & 0xFFFFFF).astype(np.float32) / float(1 << 24)), True
    if name in ('R10G10B10A2_UNORM',):
        v = view(np.uint32, 1)[:, :, 0]
        return np.stack([(v & 1023) / 1023.0, ((v >> 10) & 1023) / 1023.0, ((v >> 20) & 1023) / 1023.0,
                         (v >> 30) / 3.0], axis=-1).astype(np.float32), False
    if name in ('R11G11B10_FLOAT',):
        v = view(np.uint32, 1)[:, :, 0]
        return np.stack([unpack_float(v & 2047, 6, 5), unpack_float((v >> 11) & 2047, 6, 5),
                         unpack_float((v >> 22) & 1023, 5, 5)], axis=-1), False
    if name in ('R32_UINT',):
        return view(np.uint32, 1).astype(np.float32), False
    # Unknown: the 32-bit words as they are.
    return view(np.uint32, 1).astype(np.float32), False


def to_image(arr, depth, lo=None, hi=None):
    a = arr[:, :, :3] if arr.shape[2] >= 3 else np.repeat(arr[:, :, :1], 3, axis=2)
    if depth or lo is not None:
        if lo is None:
            lo, hi = np.percentile(a, 1), np.percentile(a, 99)
        a = (a - lo) / max(hi - lo, 1e-12)
    else:
        a = a / (1.0 + a) * 1.6 if a.max() > 1.5 else a  # float targets: a mild tone map
    return (np.clip(a, 0, 1) * 255).astype(np.uint8)


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('dump')
    ap.add_argument('--out', default=None)
    ap.add_argument('--png', default='changed', choices=['all', 'changed', 'none'])
    ap.add_argument('--threshold', type=float, default=3.0 / 255.0)
    args = ap.parse_args()
    out = args.out or os.path.join(args.dump, 'pxview')
    os.makedirs(out, exist_ok=True)
    names = plume_formats()
    px = os.path.join(args.dump, 'px')
    entries = []
    for line in open(os.path.join(px, 'pixels.txt')):
        if line.startswith('#') or not line.strip():
            continue
        p = line.split()
        entries.append(dict(frame=int(p[0]), event=int(p[1]), src=p[2], dst=p[3], gx=int(p[4]), gy=int(p[5]),
                            w=int(p[6]), h=int(p[7]), row=int(p[8]), fmt=int(p[9]), scale=float(p[10]),
                            depth=p[11] == '1', msaa=p[12] == '1',
                            kind=int(p[13]) if len(p) > 14 else -1, file=p[-1]))
    frames = sorted({e['frame'] for e in entries})
    # The rank of each (source, destination, rect) within its frame: the matching key.
    rank = collections.Counter()
    groups = collections.OrderedDict()
    for e in sorted(entries, key=lambda e: (e['frame'], e['event'])):
        base = (e['src'], e['dst'], e['gx'], e['gy'], e['w'], e['h'])
        k = base + (rank[(e['frame'],) + base],)
        rank[(e['frame'],) + base] += 1
        groups.setdefault(k, {})[e['frame']] = e
    try:
        from PIL import Image
    except ImportError:
        Image = None
    lines = ['%d frames: %s; threshold %g' % (len(frames), ' '.join(map(str, frames)), args.threshold),
             'event  source   -> dest      size       format             changed pixels per frame (vs the median)'
             '            max diff']
    for k, per in sorted(groups.items(), key=lambda kv: min(e['event'] for e in kv[1].values())):
        e0 = per[min(per)]
        fname = names[e0['fmt']] if e0['fmt'] < len(names) else 'fmt%d' % e0['fmt']
        arrays = {}
        for f, e in per.items():
            raw = open(os.path.join(px, e['file']), 'rb').read()
            arrays[f], depth = decode(raw, fname, e['w'], e['h'], e['row'], e['kind'])
        stack = np.stack([arrays[f] for f in sorted(arrays)])
        med = np.median(stack, axis=0)
        diff = np.abs(stack - med).max(axis=3)
        thr = args.threshold if not e0['depth'] else 1e-6
        changed = [(d > thr).sum() for d in diff]
        mx = float(diff.max())
        lines.append('%5d  %s -> %s  %4dx%-4d  %-18s %s   %.4g' % (
            e0['event'], k[0], k[1], e0['w'], e0['h'], fname[:18],
            ' '.join('%6d' % c for c in changed), mx))
        if Image is not None and (args.png == 'all' or (args.png == 'changed' and max(changed) > 0)):
            lo = hi = None
            if e0['depth'] or stack[..., :3].max() > 1.5:
                lo, hi = float(np.percentile(stack[..., 0], 1)), float(np.percentile(stack[..., 0], 99))
            tiles = [to_image(stack[i], e0['depth'], lo, hi) for i in range(len(stack))]
            dmax = max(float(np.percentile(diff, 99.9)), thr * 4, 1e-9)
            dtiles = [np.repeat((np.clip(diff[i] / dmax, 0, 1) * 255).astype(np.uint8)[:, :, None], 3, axis=2)
                      for i in range(len(stack))]
            top = np.concatenate(tiles, axis=1)
            bottom = np.concatenate(dtiles, axis=1)
            img = Image.fromarray(np.concatenate([top, bottom], axis=0))
            if img.width > 4096:
                img = img.resize((4096, int(img.height * 4096 / img.width)))
            img.save(os.path.join(out, 'e%04d_%s_%s_%dx%d.png' % (e0['event'], k[0], k[1], e0['w'], e0['h'])))
    open(os.path.join(out, 'report.txt'), 'w').write('\n'.join(lines) + '\n')
    print('\n'.join(lines))


if __name__ == '__main__':
    main()
