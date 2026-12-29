#!/bin/bash
# ryu.sh NAME SECONDS PAD [EVERY]: runs the test build (make -C switch game TEST=1) in Ryujinx with
# its own profile in ryu/, headless, and takes a screenshot every EVERY seconds into run/NAME/.
W=$(cd "$(dirname "$0")/.." && pwd); P=$W/ryu; D=$P/sdcard/switch/thug-nx; O=$W/run/$1; N=${4:-5}
mkdir -p "$O"; rm -f "$O"/*.png; rm -rf "$D/logs"
{ echo "FEPOR_PAD=$3"; echo "FEPOR_PAD_CLOCK=frames"; [ -n "$WIDE" ] && echo "FEPOR_WIDE=$WIDE"; [ -n "$LEVEL" ] && echo "FEPOR_LEVEL=$LEVEL"; [ -n "$SPEED" ] && echo "FEPOR_SPEED=$SPEED"; [ -n "$MENU" ] && echo "FEPOR_MENU=1"; [ -n "$EXTRA" ] && printf '%b\n' "$EXTRA"; } > "$D/env.txt"
[ -n "$SETTINGS" ] && printf '%b' "$SETTINGS" > "$D/settings.ini"
# RYUPATCH: a script IN OUT that replaces instructions Ryujinx does not know (vector FCVTPS and the like); none: a plain copy
if [ -n "$RYUPATCH" ]; then python3 -I "$RYUPATCH" "$W/build/switch/${NRO:-thug-nx-test}.nro" "$P/test.nro"; else cp "$W/build/switch/${NRO:-thug-nx-test}.nro" "$P/test.nro"; fi
ulimit -c 0
timeout -k 5 "$2" gamescope --backend headless -W 1280 -H 720 -r 60 -- /usr/bin/ryujinx -r "$P" --fullscreen "$P/test.nro" > "$P/ryu.log" 2>&1 &
G=$!; S=
for i in $(seq 1 40); do S=$(grep -o "wayland display '[^']*'\|gamescope-[0-9]*" "$P/ryu.log" | grep -o 'gamescope-[0-9]*' | tail -1); [ -n "$S" ] && break; sleep .5; done
t=0; while kill -0 $G 2>/dev/null; do sleep "$N"; t=$((t+N)); GAMESCOPE_WAYLAND_DISPLAY=$S gamescopectl screenshot "$O/$(printf %03d $t).png" >/dev/null 2>&1; done
cp "$D"/logs/* "$O/" 2>/dev/null; cp "$P/ryu.log" "$O/"; ls "$O"
ffmpeg -v error -y -pattern_type glob -i "$O/*.png" -vf "scale=640:-1,tile=3x${ROWS:-5}" -frames:v 1 "$O/sheet.jpg"
