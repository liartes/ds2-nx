#!/usr/bin/env bash
# A test run of the NRO in Ryujinx on the build machine (no screen: weston headless + Xwayland, as
# operation-darkness-nx's tools/distant). Run it there, from the tree (or: tools/linux/ryzen.sh run tools/linux/ryujinx.sh ...).
#
#   tools/linux/ryujinx.sh <name> <seconds> ['key = value' ...]
#
# Ryujinx runs from its own data folder (~/ryujinx-instances/ds2, copied once from ~/.config/Ryujinx without the other
# ports' cards: keys, firmware, settings), so these runs touch nothing of the other projects. Its emulated card gets
#   sdmc:/switch/ds2-nx/ds2.nro           the NRO (NRO=..., default out/nx_dk/ds2.nro)
#   sdmc:/switch/ds2-nx/ds2.toml          app/ds2_switch.toml (or BASE=<toml>) with the given lines replacing their keys
#   sdmc:/switch/ds2-nx/game_root         a link to assets/game_root
#   sdmc:/switch/ds2-nx/ds2/              the content root (saves, and disc 2's Compatibility Pack from
#                                         assets/dlc_content: tools/install_dlc.py), kept from one run to the next
# Results in out/ryujinx/<name>/: ds2.toml used, the game's logs (logs/rex), Ryujinx's own log, window captures.
#   FENETRE="<first s> <last s> <step s>"  window captures (xwd -> PNG) every step seconds
#   PAD="<ds2_input_script>"               scripted controller (app/src/ds2_input_script.h), e.g. "20:start,25:a"
#   BURST="<first s> <count> <interval s>"  a burst of window captures (sub-second intervals: flicker from frame to frame)
#   SANS_GUI=1                             Ryujinx without its interface (the game window only)
#   FRESH=1                                start without saves (everything in ds2/ but the Compatibility Pack)
set -euo pipefail
source "$(dirname "${BASH_SOURCE[0]}")/env.sh"
NAME="$1"; SECONDS_RUN="$2"; shift 2
RYU_BUILD="${RYU_BUILD:-$DS2_TOOLS/ryujinx/build}"
INSTANCE="${RYU_INSTANCE:-$HOME/ryujinx-instances/ds2}"
NRO="${NRO:-$ROOT/out/nx_dk/ds2.nro}"
BASE="${BASE:-$ROOT/app/ds2_switch.toml}"
OUT="$ROOT/out/ryujinx/$NAME"
[ -f "$NRO" ] || { echo "no $NRO"; exit 1; }
[ -d "$ROOT/assets/game_root" ] || { echo "no assets/game_root"; exit 1; }

if [ ! -d "$INSTANCE" ]; then
  mkdir -p "$(dirname "$INSTANCE")"
  rsync -a --exclude 'sdcard/switch/*' --exclude 'Logs/*' --exclude 'games/*' "$HOME/.config/Ryujinx/" "$INSTANCE/"
fi
# The sound: SDL3 at full volume by default. RYU_MUTE=1 for the Dummy back end at volume 0 (when someone uses the build
# machine's desktop), but then the game runs at another pace (its intro and menus wait on the audio) and the pad
# scripts fall out of step: the standard runs keep the sound. This instance only.
python3 - "$INSTANCE/Config.json" "${RYU_MUTE:-}" <<'PYEOF'
import json, sys
p, mute = sys.argv[1], sys.argv[2] == "1"
d = json.load(open(p))
want = ("Dummy", 0) if mute else ("SDL3", 1)
if (d.get("audio_backend"), d.get("audio_volume")) != want:
    d["audio_backend"], d["audio_volume"] = want
    json.dump(d, open(p, "w"), indent=2)
PYEOF
SD="$INSTANCE/sdcard/switch/ds2-nx"
mkdir -p "$SD" "$OUT"
rm -rf "$OUT"/* "$SD/logs"
cp "$NRO" "$SD/ds2.nro"
ln -sfn "$ROOT/assets/game_root" "$SD/game_root"
mkdir -p "$SD/ds2"
[ -n "${FRESH:-}" ] && find "$SD/ds2" -mindepth 1 -maxdepth 1 ! -name 0000000000000000 -exec rm -rf {} +
[ -d "$ROOT/assets/dlc_content" ] && rsync -a "$ROOT/assets/dlc_content/" "$SD/ds2/"

# The settings: the base, then each given line in place of its key (a TOML file with a key twice is invalid).
cp "$BASE" "$SD/ds2.toml"
[ -n "${PAD:-}" ] && set -- "$@" "ds2_input_script = \"$PAD\""
# No firmware installed in Ryujinx: no shared font, and asking the pl service for one stops the emulator.
if [ -z "$(ls -A "$INSTANCE/bis/system/Contents/registered" 2>/dev/null)" ]; then
  set -- "ds2_system_font = false" "$@"
fi
for l in "$@"; do
  key="$(echo "${l%%=*}" | tr -d ' ')"
  sed -i "/^$key *=/d" "$SD/ds2.toml"
  echo "$l" >> "$SD/ds2.toml"
done
python3 -c 'import sys, tomllib; tomllib.load(open(sys.argv[1], "rb"))' "$SD/ds2.toml"
cp "$SD/ds2.toml" "$OUT/"

DISPLAY="$("$ROOT/tools/linux/screen.sh")"; export DISPLAY
if [ -n "${FENETRE:-}" ]; then
  (
    set -- $FENETRE
    t=$1
    sleep "$t"
    while [ "$t" -le "$2" ]; do
      w="$(xdotool search --name "Ryujinx|Dark Souls|ds2" 2>/dev/null | tail -1)"
      [ -n "$w" ] && xwd -silent -id "$w" > "$OUT/window_$(printf %04d "$t").xwd" 2>/dev/null
      sleep "$3"; t=$((t + $3))
    done
  ) &
fi
if [ -n "${BURST:-}" ]; then
  (
    set -- $BURST
    sleep "$1"
    for i in $(seq -w 1 "$2"); do
      w="$(xdotool search --name "Ryujinx|Dark Souls|ds2" 2>/dev/null | tail -1)"
      [ -n "$w" ] && xwd -silent -id "$w" > "$OUT/burst_$i.xwd" 2>/dev/null
      sleep "$3"
    done
  ) &
fi
(cd "$RYU_BUILD" && DOTNET_ROOT="$DS2_TOOLS/dotnet10" timeout "$SECONDS_RUN" ./Ryujinx \
  ${SANS_GUI:+--no-gui --use-main-config} -r "$INSTANCE" "$SD/ds2.nro" > "$OUT/ryujinx.log" 2>&1) || true
wait
for f in "$OUT"/window_*.xwd "$OUT"/burst_*.xwd; do
  [ -e "$f" ] || continue
  python3 "$ROOT/tools/linux/xwd2png.py" "$f" "${f%.xwd}.png" && rm -f "$f"
done
cp -r "$SD/logs" "$OUT/" 2>/dev/null || true
cp "$INSTANCE/sdcard/switch/rex_stderr.log" "$INSTANCE/sdcard/switch/rex_profile.log" "$OUT/" 2>/dev/null || true
echo "== $OUT"
ls "$OUT"
grep -rh -E "FATAL|critical|Call to invalid" "$OUT" 2>/dev/null | head -5 || true
