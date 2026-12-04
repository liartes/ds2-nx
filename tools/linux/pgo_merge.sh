#!/usr/bin/env bash
# Profile-guided optimisation, step 2 of 3, on Linux (tools/win/pgo_merge.ps1's job). Step 1 is the instrumented NRO
# (tools/linux/build_switch.sh --build-dir out/nx_pgo --pgo generate), played on the console: it writes
# pgo/ds2_pgo_<N>.stream next to the NRO (app/src/ds2_pgo.cpp). Copy that folder here and run this: every session's
# counts are added into the .gcda files of the profile folder (devkitA64's gcov-tool merge-stream, in the devkitPro
# container), then their summary is filled in (tools/pgo_summary.py). Step 3: build_switch.sh --pgo use [--lto].
#
#   tools/linux/pgo_merge.sh <folder with the ds2_pgo_*.stream files> [<profile folder, default pgo/>]
#
# The streams name the .gcda files they fill by the profile folder's absolute path on the machine that built the
# instrumented NRO (DS2_PGO_DIR, -fprofile-generate=<it>): merge on that machine. merge-stream ADDS to .gcda files
# already there, so this stops if the profile folder has any (move them aside first).
set -euo pipefail
source "$(dirname "${BASH_SOURCE[0]}")/env.sh"
STREAMS="$(realpath "${1:?folder with the ds2_pgo_*.stream files}")"
OUT="$(realpath -m "${2:-$ROOT/pgo}")"
shopt -s nullglob
files=("$STREAMS"/ds2_pgo_*.stream)
[ ${#files[@]} -gt 0 ] || { echo "no ds2_pgo_*.stream in $STREAMS"; exit 1; }
mkdir -p "$OUT"
existing=("$OUT"/*.gcda)
[ ${#existing[@]} -eq 0 ] || { echo "$OUT already has .gcda files: move them aside first (merge-stream adds to them)"; exit 1; }
for f in "${files[@]}"; do
  echo "merging $(basename "$f") ($(du -m "$f" | cut -f1) MB)"
  ds2_in_container "/opt/devkitpro/devkitA64/bin/aarch64-none-elf-gcov-tool merge-stream '$f'"
done
count=$(ls "$OUT"/*.gcda 2>/dev/null | wc -l)
[ "$count" -gt 0 ] || { echo "no .gcda in $OUT after merging: the streams name another folder (merge on the machine that built the instrumented NRO)"; exit 1; }
"$PY" "$ROOT/tools/pgo_summary.py" "$OUT" "${#files[@]}"
echo "${#files[@]} session(s) merged into $count file(s) in $OUT"
