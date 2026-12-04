#!/usr/bin/env bash
# The standard Ryujinx check of a build (run on the build machine): a new game from the title screen to Things Betwixt
# in play, then the walk forward out of the starting circle. Same pad script and captures every time, so two runs can
# be compared picture by picture.
#
#   tools/linux/ryujinx_smoke.sh <name> ['key = value' ...]      (NRO=... for another NRO than out/nx_dk/ds2.nro)
#
# Prints the errors (FATAL, critical, Ryujinx's unhandled exceptions), the profiler's last lines, and makes
# out/ryujinx/<name>/sheet.png: every capture in one picture (4 a row).
set -euo pipefail
source "$(dirname "${BASH_SOURCE[0]}")/env.sh"
NAME="$1"; shift
# 25-35 s: the notices and the title; 45-115 s: New Game and the screen options; 130-145 s: the prologue skipped;
# 150-330 s: A through the loading and the first prompts; 335-365 s: forward (left stick up), then a turn.
PAD="$(python3 -c "
s=['25:start','35:start']+[f'{t}:a' for t in range(45,120,6)]+['130:start','135:a','140:start','145:a']
s+=[f'{t}:a' for t in range(150,330,4)]+['335-355:lup','356-362:lright','363-370:lup']
print(','.join(s))")"
# SMOKE_END / SMOKE_FENETRE: a shorter run (e.g. one capture in play: SMOKE_END=262 SMOKE_FENETRE="255 255 15").
FRESH=1 PAD="$PAD" FENETRE="${SMOKE_FENETRE:-120 375 15}" "$ROOT/tools/linux/ryujinx.sh" "$NAME" "${SMOKE_END:-380}" "$@" \
  > /dev/null 2>&1 || true
OUT="$ROOT/out/ryujinx/$NAME"
echo "== $NAME"
echo "Ryujinx unhandled exceptions: $(grep -c "Unhandled exception" "$OUT/ryujinx.log" || true)"
grep -h -E "FATAL|\[critical\]|Call to invalid" "$OUT"/logs/*.log 2>/dev/null | cut -c1-220 | head -5 || true
grep -h -E "\[error\]" "$OUT"/logs/*.log 2>/dev/null | grep -v ResolvePath | cut -c1-200 | sort | uniq -c | sort -rn | head -5 || true
grep -h "\[profiler\]" "$OUT"/logs/*.log 2>/dev/null | tail -2 | cut -c1-200 || true
python3 - "$OUT" <<'EOF'
import glob, sys
from PIL import Image
fs = sorted(glob.glob(sys.argv[1] + '/window_*.png'))
if fs:
    ims = [Image.open(f).crop((14, 36, 1266, 738)).resize((416, 234)) for f in fs]
    sheet = Image.new('RGB', (4 * 416, (len(ims) + 3) // 4 * 234))
    for i, im in enumerate(ims):
        sheet.paste(im, ((i % 4) * 416, (i // 4) * 234))
    sheet.save(sys.argv[1] + '/sheet.png')
print(f'{len(fs)} captures -> {sys.argv[1]}/sheet.png')
EOF
