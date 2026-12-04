#!/usr/bin/env bash
# One console run with a video (ds2-nx 2026-11-22, the hearth flicker): NAME TOML [CAPTURE_AT_S=120] [RAM_MHZ]
# ROI / EXCL (flicker_score.py options) from the environment; output in out/console/hearth/NAME.
# The test toml goes in as ds2.toml (the user's is set aside as ds2-user-1122.toml before the campaign), the game is
# launched from HOME (the Dark Souls II tile selected), the last 30 s are saved with Capture held, the game is closed,
# the clip and the log are fetched and scored.
set -uo pipefail
NAME=$1; TOML=$2; AT=${3:-120}; RAM=${4:-}
ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)"
SR="python3 $ROOT/tools/switch_remote.py"
OUT=$ROOT/out/console/hearth/$NAME
mkdir -p "$OUT"
export PYTHONPATH="${FLICKER_PYLIB:-$PYTHONPATH}"  # PyAV + numpy (pip install --target <dir> av numpy)
log() { echo "[$(date +%H:%M:%S)] $*" | tee -a "$OUT/run.txt"; }

t=$(timeout 20 $SR title 2>&1) || { log "console unreachable: $t"; exit 2; }
if echo "$t" | grep -qi 05084ADBFD62B000; then log "the game is running: nothing touched"; exit 3; fi
if [ -n "$RAM" ]; then
  timeout 60 $SR sysclk-set 05084ADBFD62B000 handheld_mem "$RAM" >>"$OUT/run.txt" 2>&1
  timeout 60 $SR sysclk-set 05084ADBFD62B000 docked_mem "$RAM" >>"$OUT/run.txt" 2>&1
fi
cp "$TOML" "$OUT/ds2.toml"
timeout 60 $SR put "$TOML" ds2.toml >>"$OUT/run.txt" 2>&1 || { log "put failed"; exit 4; }
timeout 20 $SR shot "$OUT/home.jpg" >/dev/null 2>&1
DUMPS_BEFORE=$(timeout 60 $SR ls dumps 2>/dev/null | awk '{print $NF}' | grep -E '^[0-9]{3}$' | sort | tail -1)
log "launch ($NAME, ram ${RAM:-as set}, capture at ${AT}s)"
timeout 20 $SR click A >/dev/null 2>&1
start=$(date +%s)
sleep 10
t=$(timeout 20 $SR title 2>&1)
if ! echo "$t" | grep -qi 05084ADBFD62B000; then log "not the game after launch: '$t'"; exit 5; fi
for s in 60 95; do
  sleep $(( start + s - $(date +%s) ))
  timeout 25 $SR shot "$OUT/shot_$s.jpg" >/dev/null 2>&1
done
sleep $(( start + AT - $(date +%s) ))
timeout 20 $SR hold CAPTURE 1500 >>"$OUT/run.txt" 2>&1
log "capture held"
# WAIT_DUMP=1: a frame dump's second level is being written (ds2_framedump_pixels): wait for the new dump folder's
# px/pixels.txt (written last) before closing the game, up to WAIT_DUMP_S seconds (default 240).
if [ -n "${WAIT_DUMP:-}" ]; then
  waited=0
  while [ $waited -lt ${WAIT_DUMP_S:-240} ]; do
    newest=$(timeout 60 $SR ls dumps 2>/dev/null | awk '{print $NF}' | grep -E '^[0-9]{3}$' | sort | tail -1)
    if [ -n "$newest" ] && [ "$newest" != "${DUMPS_BEFORE:-}" ] && \
       timeout 60 $SR ls "dumps/$newest/px" 2>/dev/null | grep -q pixels.txt; then
      log "dump $newest written"
      echo "$newest" > "$OUT/dump_number.txt"
      break
    fi
    sleep 10; waited=$((waited + 10))
  done
fi
sleep 8
timeout 25 $SR shot "$OUT/shot_end.jpg" >/dev/null 2>&1
# Close the game: HOME, X, A (confirm), only while the game is the running title (after a crash, A on HOME would
# launch it again).
t=$(timeout 20 $SR title 2>&1)
if echo "$t" | grep -qi 05084ADBFD62B000; then
  timeout 20 $SR click HOME >/dev/null 2>&1; sleep 2
  t=$(timeout 20 $SR title 2>&1)
  if echo "$t" | grep -qi 05084ADBFD62B000; then
    timeout 20 $SR click X >/dev/null 2>&1; sleep 1.5
    timeout 20 $SR click A >/dev/null 2>&1; sleep 5
  fi
else
  log "the game is not running at the close (crashed?): '$t'"
  timeout 20 $SR shot "$OUT/crash.jpg" >/dev/null 2>&1
  timeout 20 $SR click HOME >/dev/null 2>&1; sleep 2  # the error dialog closed (HOME, never A)
fi
t=$(timeout 20 $SR title 2>&1)
log "after close: title '$t'"
timeout 20 $SR shot "$OUT/closed.jpg" >/dev/null 2>&1
# The clip: the newest mp4 of today's album.
day=/emuMMC/RAW1/Nintendo/Album/$(date +%Y/%m/%d)
clip=$(timeout 60 $SR album-ls "$day" 2>/dev/null | awk '{print $NF}' | grep mp4 | sort | tail -1)
launched=$(date -d @$start +%Y%m%d%H%M%S)
if [ -n "$clip" ] && [ "${clip:0:14}" \< "$launched" ]; then
  log "no clip of this run (newest $clip is older than the launch)"
  clip=""
fi
if [ -n "$clip" ]; then
  timeout 300 $SR album-get "$day/$clip" "$OUT/clip.mp4" >>"$OUT/run.txt" 2>&1
  echo "$clip" > "$OUT/clip_name.txt"
fi
# The log: the newest numbered one.
lg=$(timeout 60 $SR ls logs 2>/dev/null | awk '{print $NF}' | grep -E '^ds2_[0-9]+\.log$' | sort | tail -1)
[ -n "$lg" ] && timeout 300 $SR get "logs/$lg" "$OUT/$lg" >>"$OUT/run.txt" 2>&1
log "clip $clip, log $lg"
if [ -f "$OUT/clip.mp4" ]; then
  python3 $ROOT/tools/linux/flicker_score.py "$OUT/clip.mp4" ${ROI:+--roi $ROI} ${EXCL:-} --heat "$OUT/heat.png" \
    --json "$OUT/score.json" | tee -a "$OUT/run.txt"
fi
