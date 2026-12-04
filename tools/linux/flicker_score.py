#!/usr/bin/env python3
"""Flicker score of a console video (ds2-nx, 2026-11-22): the lighting flicker by the hearth / wall torches.

The bug: small patches of a lit surface switch between two levels from one frame to the next while the camera is
still (A-B-A over three frames), on top of the fire light's own smooth variation. This counts, on the frames where the
camera does not move, the pixels that go up then back (or down then back) by more than a threshold over three
frames, after dividing out the overall light level (the fire's flicker scales the whole lit area), and writes a heat
map (how many times each pixel reversed).

Needs PyAV and numpy (pip install --target <dir> av numpy; PYTHONPATH=<dir>).

    flicker_score.py VIDEO.mp4 [--roi x0,y0,x1,y1] [--exclude x0,y0,x1,y1 ...] [--threshold 8] [--start S]
                     [--seconds N] [--heat OUT.png] [--json OUT.json]

Prints: static triples, mean reversals a static triple in the ROI, the per-pixel maximum count, and the top cells
(32x32 pixels) by reversals, so a run can be compared with another of the same camera position.
"""
import argparse
import json
import sys

import av
import numpy as np


def rect(text):
    x0, y0, x1, y1 = (int(v) for v in text.split(','))
    return x0, y0, x1, y1


def gain(a, b, mask):
    """The light level of a over b: the median ratio on mid-level pixels of the mask."""
    sel = mask & (a > 20) & (a < 235) & (b > 20) & (b < 235)
    if sel.sum() < 1000:
        return 1.0
    return float(np.median(a[sel] / b[sel]))


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('video')
    ap.add_argument('--roi', type=rect, default=None)
    ap.add_argument('--exclude', type=rect, action='append', default=[])
    ap.add_argument('--threshold', type=float, default=8.0)
    ap.add_argument('--start', type=float, default=0.0)
    ap.add_argument('--seconds', type=float, default=0.0)
    ap.add_argument('--moving', type=float, default=0.04,
                    help='a triple is skipped when this fraction of the ROI changes by > 12 between its outer frames')
    ap.add_argument('--heat', default=None)
    ap.add_argument('--json', default=None)
    args = ap.parse_args()

    container = av.open(args.video)
    stream = container.streams.video[0]
    rate = float(stream.average_rate or 30)
    frames = []
    heat = None
    mask = None
    triples = static = 0
    counts = []
    for index, frame in enumerate(container.decode(stream)):
        t = index / rate
        if t < args.start:
            continue
        if args.seconds and t > args.start + args.seconds:
            break
        y = frame.to_ndarray(format='gray').astype(np.float32)
        if mask is None:
            h, w = y.shape
            mask = np.zeros((h, w), bool)
            x0, y0, x1, y1 = args.roi or (0, 0, w, h)
            mask[y0:y1, x0:x1] = True
            for ex in args.exclude:
                mask[ex[1]:ex[3], ex[0]:ex[2]] = False
            heat = np.zeros((h, w), np.int32)
        frames.append(y)
        if len(frames) < 3:
            continue
        if len(frames) > 3:
            frames.pop(0)
        a, b, c = frames
        triples += 1
        # The camera still: the outer frames alike (the fire's light divided out).
        g_ac = gain(c, a, mask)
        moved = (np.abs(c - g_ac * a) > 12) & mask
        if moved.sum() > args.moving * mask.sum():
            continue
        static += 1
        g_ba = gain(b, a, mask)
        g_bc = gain(b, c, mask)
        up = b - g_ba * a
        back = b - g_bc * c
        th = args.threshold
        rev = (((up > th) & (back > th)) | ((up < -th) & (back < -th))) & mask
        heat += rev
        counts.append(int(rev.sum()))
    container.close()
    if heat is None:
        sys.exit('no frames decoded')

    cells = []
    h, w = heat.shape
    for cy in range(0, h, 32):
        for cx in range(0, w, 32):
            s = int(heat[cy:cy + 32, cx:cx + 32].sum())
            if s:
                cells.append((s, cx, cy))
    cells.sort(reverse=True)
    result = {
        'video': args.video,
        'frames_rate': rate,
        'triples': triples,
        'static_triples': static,
        'mean_reversals': (sum(counts) / len(counts)) if counts else 0.0,
        'pixel_max': int(heat.max()),
        'pixels_over_3': int((heat > 3).sum()),
        'top_cells': [{'x': cx, 'y': cy, 'reversals': s} for s, cx, cy in cells[:12]],
        'threshold': args.threshold,
        'roi': args.roi,
        'exclude': args.exclude,
    }
    print('%s: %d triples, %d static; %.1f reversals a static triple; pixel max %d; pixels over 3: %d' %
          (args.video, triples, static, result['mean_reversals'], result['pixel_max'], result['pixels_over_3']))
    for c in result['top_cells'][:6]:
        print('  cell %4d,%3d  %d' % (c['x'], c['y'], c['reversals']))
    if args.json:
        with open(args.json, 'w') as f:
            json.dump(result, f, indent=1)
    if args.heat:
        from PIL import Image
        # The last frame, dimmed, with the reversals in red.
        base = (frames[-1] * 0.5).clip(0, 255).astype(np.uint8)
        top = max(1, int(heat.max()))
        red = np.clip(heat * (255.0 / min(top, 20)), 0, 255).astype(np.uint8)
        img = np.stack([np.maximum(base, red), base, base], axis=-1)
        img[~mask] = (img[~mask] * 0.6).astype(np.uint8)
        Image.fromarray(img).save(args.heat)


if __name__ == '__main__':
    main()
