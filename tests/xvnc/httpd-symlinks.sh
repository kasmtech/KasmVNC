#!/usr/bin/env bash
# Web server symlinks: a link placed in the -httpd directory may point outside
# it (that is how ~/Downloads is published, as www/Downloads/Downloads). Under
# such a link, files and directories must stay inside the linked directory: a
# symlink the session user makes in ~/Downloads to a file elsewhere must not
# be served.
#
# Usage: tests/xvnc/httpd-symlinks.sh [XVNC]   (default: Xvnc on PATH)
# Needs curl. Starts Xvnc on display :78, port 6978.
set -u
XVNC=${1:-Xvnc}
DISP=78
PORT=6978
WORK=$(mktemp -d)
fail=0

mkdir -p "$WORK/www/Downloads" "$WORK/home/Downloads" "$WORK/outside"
printf index >"$WORK/www/index.html"
ln -s "$WORK/home/Downloads" "$WORK/www/Downloads/Downloads"
printf plain >"$WORK/home/Downloads/plain.txt"
ln -s plain.txt "$WORK/home/Downloads/link-inside.txt"
printf secret >"$WORK/outside/secret.txt"
ln -s "$WORK/outside/secret.txt" "$WORK/home/Downloads/link-outside.txt"
ln -s "$WORK/outside" "$WORK/home/Downloads/outdir"

"$XVNC" :$DISP -interface 127.0.0.1 -PublicIP 127.0.0.1 -websocketPort $PORT \
  -sslOnly 0 -disableBasicAuth -SecurityTypes None -httpd "$WORK/www" \
  >"$WORK/xvnc.log" 2>&1 &
xvnc=$!
curl -s -o /dev/null --retry 20 --retry-connrefused --retry-delay 1 \
  "http://127.0.0.1:$PORT/index.html"

check() { # check PATH WANT_STATUS [WANT_BODY]
  local out status body
  out=$(curl -s -w '\n%{http_code}' "http://127.0.0.1:$PORT$1")
  status=${out##*$'\n'}
  body=${out%$'\n'*}
  if [ "$status" = "$2" ] && { [ -z "${3:-}" ] || [ "$body" = "$3" ]; } &&
     [[ "$body" != *secret* ]]; then
    echo "PASS $1: $status"
  else
    echo "FAIL $1: $status '$(printf %s "$body" | head -c 60)', want $2 ${3:-}"
    fail=1
  fi
}

check /index.html 200 index
check /Downloads/Downloads/ 200
check /Downloads/Downloads/plain.txt 200 plain
check /Downloads/Downloads/link-inside.txt 200 plain
check /Downloads/Downloads/link-outside.txt 404
check /Downloads/Downloads/outdir/secret.txt 404
check /Downloads/Downloads/outdir/ 404

kill $xvnc 2>/dev/null
wait $xvnc 2>/dev/null
rm -rf "$WORK"
exit $fail
