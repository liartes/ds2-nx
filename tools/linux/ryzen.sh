#!/usr/bin/env bash
# The big builds on the build machine (ssh host "ryzen", 12 cores, 30 GB), with this tree as the source of truth:
#
#   tools/linux/ryzen.sh push              rsync this tree to the same path there. Never sent nor deleted there: pgo/ (the
#                                          merged PGO profile, made there by tools/linux/pgo_merge.sh),
#                                          out/, app/out/, app/generated/ (each machine keeps its own builds and
#                                          code) and assets/ (the game: each machine extracts its own disc image)
#   tools/linux/ryzen.sh run <command...>  push, then run the command in the tree there (e.g. tools/linux/codegen.sh)
#   tools/linux/ryzen.sh pull <path...>    copy paths of the tree back from there (e.g. out/nx/ds2.nro)
#
# Overrides: DS2_REMOTE (ssh host, default ryzen).
set -euo pipefail
source "$(dirname "${BASH_SOURCE[0]}")/env.sh"
HOST="${DS2_REMOTE:-ryzen}"
REL="${ROOT#$HOME/}"

push() {
  ssh "$HOST" "mkdir -p ~/$REL"
  # The generated code is made again there by the codegen (and kept: the PC build re-runs it when an input changes).
  rsync -a --delete --info=stats0 \
    --exclude '/assets/' --exclude '/pgo/' --exclude '/out/' --exclude '/app/out/' --exclude '/app/generated/' --exclude '/sdk/out/' \
    --exclude '__pycache__/' --exclude '/app/thirdparty/reblue-XenosRecomp/thirdparty/dxc-bin/bin/' \
    --exclude '/app/thirdparty/reblue-XenosRecomp/thirdparty/dxc-bin/lib/' \
    "$ROOT/" "$HOST:$REL/"
}

case "${1:-}" in
  push) push;;
  run) shift; push; ssh -t "$HOST" "cd ~/$REL && $*";;
  pull) shift; for p in "$@"; do mkdir -p "$ROOT/$(dirname "$p")"; rsync -a "$HOST:$REL/$p" "$ROOT/$(dirname "$p")/"; done;;
  *) sed -n '2,10p' "$0"; exit 2;;
esac
