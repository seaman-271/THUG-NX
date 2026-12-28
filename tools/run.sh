#!/bin/bash
# run.sh NAME SECONDS EVERY PAD [card.raw]: headless PC run; frames, log and contact sheet in run/NAME
W=$(cd "$(dirname "$0")/.." && pwd); D=$W/run/$1; mkdir -p "$D"; cd "$D" || exit 1; rm -rf fr log.txt; mkdir fr
FEPOR_SPEC_KEYS=${KEYS:+keys.txt} FEPOR_SPEED=${SPEED:-3000} FEPOR_PAD_CLOCK=frames FEPOR_PAD=$4 FEPOR_DUMP_FRAMES=fr FEPOR_DUMP_EVERY=$3 FEPOR_DRAW_LAST=${LAST:-2} \
  FEPOR_WATCHDOG=$(($2+10)) nice -n 5 "$W/build/${BIN:-host/fepor-rt-host}" --iso "$W/game.rvz" --card "${5:-none}" --seconds "$2" > log.txt 2>&1
echo "$1 rc $?"
f=(fr/*.ppm); [ -e "${f[0]}" ] && echo "${#f[@]} frames" && python3 "$W/tools/sheet.py" sheet.png 6 "${f[@]}"
tail -n "${TAIL:-45}" log.txt | cut -c1-260
