#!/usr/bin/env bash
# check_overlay.sh MSGA: the lines others draw over my shared screen, on an X
# server of its own (Xvfb; needs xdotool and ImageMagick).
set -euo pipefail
export DISPLAY=:77
T=$(mktemp -d); trap 'kill $(jobs -p) 2>/dev/null; rm -rf "$T"' EXIT
Xvfb :77 -screen 0 1000x600x24 >/dev/null 2>&1 & sleep .7
mkfifo "$T/in"
"$1" --huddle-overlay 0 0 1000 600 <"$T/in" >"$T/out" & exec 5>"$T/in"
for _ in $(seq 30); do grep -q overlay-on "$T/out" && break; sleep .1; done
grep -q overlay-on "$T/out" || { echo "check: the overlay never started"; exit 1; }
windows() { xdotool search --onlyvisible --name 'msga huddle drawing' 2>/dev/null | wc -l; }
[ "$(windows)" = 0 ] || { echo "check: it is there before anybody draws"; exit 1; }
printf 'hue u 120\nnew u .2 .5 .4 .5 .6 .5 .8 .5\n' >&5; sleep .4
[ "$(windows)" = 1 ] || { echo "check: no line appeared"; exit 1; }
px() { import -window root -crop "1x1+$1+$2" -depth 8 txt:- | tail -1 | grep -oE '#[0-9A-F]{6}'; }
[ "$(px 500 300)" = '#80FF80' ] || { echo "check: the line is $(px 500 300)"; exit 1; }
[ "$(px 500 100)" = '#000000' ] || { echo "check: ink where nothing was drawn"; exit 1; }
xdotool mousemove 500 300; W=$(xdotool search --name 'msga huddle drawing')
eval "$(xdotool getmouselocation --shell)"
[ "$WINDOW" != "$W" ] || { echo "check: it takes the mouse"; exit 1; }
printf 'end u\n' >&5; sleep 1.5; F=$(px 500 300)
[ "$F" != '#80FF80' ] || { echo "check: it doesn't fade"; exit 1; }
sleep 2
[ "$(windows)" = 0 ] || { echo "check: it stays after the last line"; exit 1; }
exec 5>&-; wait %2 && echo "check: overlay draws, lets clicks through, fades and goes"
