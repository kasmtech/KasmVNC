#!/usr/bin/env bash
# SendCutText: with -SendCutText 0, text copied in the session must not reach
# a connected viewer. With -SendCutText 1 it must (a control, so the check
# can't pass by seeing nothing at all).
#
# Usage: tests/xvnc/send-cut-text.sh [XVNC]   (default: Xvnc on PATH)
# Needs python3 and xclip. Starts Xvnc on display :77, port 6977.
set -u
XVNC=${1:-Xvnc}
HERE=$(cd "$(dirname "$0")" && pwd)
DISP=77
PORT=6977
WORK=$(mktemp -d)
fail=0

run() { # run SENDCUTTEXT WANT
  local mark="kasmvnc-sendcuttext-$1-$$"
  "$XVNC" :$DISP -interface 127.0.0.1 -PublicIP 127.0.0.1 -websocketPort $PORT \
    -sslOnly 0 -disableBasicAuth -SecurityTypes None -httpd "$WORK" \
    -SendCutText "$1" >"$WORK/xvnc-$1.log" 2>&1 &
  local xvnc=$!
  for _ in $(seq 50); do
    [ -e /tmp/.X11-unix/X$DISP ] && break
    sleep 0.2
  done
  python3 "$HERE/rfbwatch.py" $PORT "$mark" 8 >"$WORK/watch-$1.out" 2>&1 &
  local watch=$!
  for _ in $(seq 50); do
    grep -q connected "$WORK/watch-$1.out" && break
    sleep 0.2
  done
  printf %s "$mark" | DISPLAY=:$DISP xclip -selection clipboard
  wait $watch
  local got
  got=$(tail -1 "$WORK/watch-$1.out")
  if [ "$got" = "$2" ]; then
    echo "PASS SendCutText=$1: clipboard $got by the viewer"
  else
    echo "FAIL SendCutText=$1: clipboard $got by the viewer, want $2"
    cat "$WORK/watch-$1.out"
    fail=1
  fi
  pkill -f "xclip -selection clipboard" 2>/dev/null
  kill $xvnc 2>/dev/null
  wait $xvnc 2>/dev/null
}

run 1 "seen"
run 0 "not seen"
rm -rf "$WORK"
exit $fail
