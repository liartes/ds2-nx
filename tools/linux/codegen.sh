#!/usr/bin/env bash
# Translates the game (default.xex) to C++ with the host code generator: the Linux side of tools/codegen.ps1, with the
# same inputs, outputs and flavours (see its header).
#
#   tools/linux/codegen.sh [classic|optimised] [--direct-calls]
#
# Input:  assets/game_root/Default.xex, app/ds2_manifest.toml. Output: app/generated, out/codegen.log,
# out/default_image.bin (the loaded image, for the post-codegen steps).
set -euo pipefail
source "$(dirname "${BASH_SOURCE[0]}")/env.sh"
cd "$ROOT"
FLAVOR="${1:-classic}"; DIRECT=""
[ "${2:-}" = "--direct-calls" ] && DIRECT=1
case "$FLAVOR" in classic|optimised) ;; *) echo "flavour: classic or optimised"; exit 2;; esac

REXGLUE="${REXGLUE:-$ROOT/sdk/out/linux-amd64/rexglue}"
[ -x "$REXGLUE" ] || { echo "no $REXGLUE: run tools/linux/setup_tools.sh"; exit 1; }
XEX=assets/game_root/Default.xex
[ -f "$XEX" ] || { echo "no $XEX: extract your disc image with tools/extract_iso.py first"; exit 1; }

mkdir -p out
if [ "$FLAVOR" = optimised ]; then
  { printf '# optimised codegen: written by tools\\codegen.ps1 -Flavor optimised from perf_overrides.toml.\n'
    cat app/perf_overrides.toml; } | tr -d '\r' > app/codegen_flavor.toml
else
  printf '%s\n' '# classic codegen: no extra options (tools\codegen.ps1 -Flavor classic writes this file; -Flavor optimised' \
    '# copies perf_overrides.toml here). Included by ds2_manifest.toml.' > app/codegen_flavor.toml
fi

echo "== codegen ($FLAVOR) with $REXGLUE"
set +e
(cd app && REX_MAX_JUMP_TABLE_ENTRIES=1024 REXGLUE_DUMP_IMAGE="$ROOT/out/default_image.bin" \
  "$REXGLUE" codegen ds2_manifest.toml > "$ROOT/out/codegen.log" 2>&1)
code=$?
set -e
tail -30 out/codegen.log
[ $code -eq 0 ] || { echo "codegen failed (exit $code), see out/codegen.log"; exit $code; }

REXSDK_DIR="$ROOT/sdk" "$PY" tools/post_codegen.py
if [ -n "$DIRECT" ] && [ "$FLAVOR" = classic ]; then
  "$PY" tools/direct_calls.py --gen app/generated/default
fi
echo "done ($FLAVOR codegen): app/generated"
