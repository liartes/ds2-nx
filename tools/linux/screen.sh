#!/bin/sh
# A virtual screen on the build machine without a monitor (from operation-darkness-nx tools/distant/ecran.sh): weston
# headless (GL) with Xwayland; Xvfb is not enough (no DRI3: Vulkan presents nothing there). Prints the DISPLAY.
export XDG_RUNTIME_DIR="${XDG_RUNTIME_DIR:-/run/user/$(id -u)}"
LOG=/tmp/weston-ds2.log
if ! pgrep -u "$(id -u)" -f "weston --backend=headless.*wl-ds2" >/dev/null; then
  nohup weston --backend=headless --renderer=gl --xwayland --socket=wl-ds2 --width=1920 --height=1080 \
    >"$LOG" 2>&1 &
  for _ in 1 2 3 4 5 6 7 8 9 10; do
    grep -q "xserver listening on display" "$LOG" 2>/dev/null && break
    sleep 0.5
  done
fi
sed -n 's/.*xserver listening on display \(:[0-9]*\).*/\1/p' "$LOG" | tail -1
