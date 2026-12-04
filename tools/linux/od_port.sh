#!/usr/bin/env bash
# Takes one commit of operation-darkness-nx-renut (the same sa2-nx 1.0.3.1 Renut and sa2-nx SDK as this port) into this
# tree by a three-way merge of each file it changed: base = the file before the commit, ours = this tree's file,
# theirs = the file after the commit. Its src/renut_engine maps to app/src/renut_engine; sdk/ stays sdk/ (the SDK part of
# OD lives in patches/sa2-nx-sdk.patch, not in its commits: take it by hand). Other paths are listed, not taken.
#
#   tools/linux/od_port.sh <commit> [path filter (regex)]
#
# Conflicts are left in the files with the usual markers; the script prints which files have them. Nothing is committed.
set -euo pipefail
ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)"
OD="${OD_TREE:-$HOME/workspace/operation-darkness-nx-renut}"
C="$1"; FILTER="${2:-.}"
TMP="$(mktemp -d)"
trap 'rm -r -- "$TMP"' EXIT
git -C "$OD" diff --name-status "$C^" "$C" | while read -r st path rest; do
  case "$path" in
    src/renut_engine/*) ours="app/${path}";;
    *) echo "skipped (not Renut): $st $path"; continue;;
  esac
  echo "$path" | grep -Eq "$FILTER" || { echo "skipped (filter): $path"; continue; }
  if [ "$st" = D ]; then echo "deleted there, left here: $ours"; continue; fi
  git -C "$OD" show "$C:$path" > "$TMP/theirs"
  if [ "$st" = A ] || ! git -C "$OD" cat-file -e "$C^:$path" 2>/dev/null; then
    if [ -e "$ROOT/$ours" ]; then echo "added there, exists here (not touched): $ours"; else
      mkdir -p "$(dirname "$ROOT/$ours")"; cp "$TMP/theirs" "$ROOT/$ours"; echo "new: $ours"; fi
    continue
  fi
  [ -e "$ROOT/$ours" ] || { echo "missing here (not taken): $ours"; continue; }
  git -C "$OD" show "$C^:$path" > "$TMP/base"
  if git merge-file -L ours -L "od-base" -L "od-$C" "$ROOT/$ours" "$TMP/base" "$TMP/theirs"; then
    echo "merged: $ours"
  else
    echo "CONFLICTS: $ours ($(grep -c '^<<<<<<< ' "$ROOT/$ours"))"
  fi
done
