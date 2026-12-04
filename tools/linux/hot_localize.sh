#!/usr/bin/env bash
# The localized copies of app/src/cpu/hot (ds2_hot_localized.cpp), made again from the generated code: run on the
# build machine after a codegen change (tools/linux/ryzen.sh run tools/linux/hot_localize.sh), then pull
# app/src/cpu/hot. Each copy is tools/localize_native.py's (the function's registers as C++ locals, synced with ctx
# only around calls), with the leaf helpers named after it inlined by tools/localize_inline.py (their calls become
# their bodies, the registers passed through the caller's locals).
#   <function> [<leaf helper> ...]
set -euo pipefail
cd "$(dirname "${BASH_SOURCE[0]}")/../.."
T=out/hot; mkdir -p "$T"
make_one() {
  local f=$1; shift
  python3 tools/localize_native.py "$f" --out "$T/n_$f.h"
  local hs=()
  for h in "$@"; do python3 tools/localize_native.py "$h" --out "$T/n_$h.h"; hs+=("$T/n_$h.h"); done
  python3 tools/localize_inline.py "$T/n_$f.h" "app/src/cpu/hot/n_$f.h" "${hs[@]}"
}
make_one 82CA2258 8319E408 8319E3D0 8319B408 8319D930
make_one 82C97B00 831DCA38
make_one 832451E0
make_one 8324F4C8 832160F0
make_one 832775B8 82C9D650
# The recursive ones call themselves through their hook (the copy all the way down).
for f in 832451E0 8324F4C8; do
  sed -i "s/__imp__sub_$f(ctx, base)/sub_$f(ctx, base)/g; s/^REX_EXTERN(__imp__sub_$f);/REX_EXTERN(sub_$f);/" "app/src/cpu/hot/n_$f.h"
done
