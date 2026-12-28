#!/bin/bash
# tour.sh LEVEL SECONDS PAD: free skate in the instrumented build (build/pgo, see docs/STATUS.md): shader keys in run/tour, profile in run/prof. MAP=: vertices by the CPU
W=$(cd "$(dirname "$0")/.." && pwd); S=$W/run; cd "$W"; mkdir -p run/prof run/tour
P=$(python3 -c "
import re,sys
print(re.sub(r'L(\d+)(?:\.\.(\d+))?',lambda m:'@'+str(100000+int(m[1]))+('..'+str(100000+int(m[2])) if m[2] else ''),sys.argv[1]))" "$3")
LLVM_PROFILE_FILE=$S/prof/$1.profraw FEPOR_SPEC_OUT=$W/run/tour/$1.keys FEPOR_LEVEL=$1 FEPOR_SKIP=2 FEPOR_SPEED=1500 FEPOR_PAD_CLOCK=frames \
 FEPOR_PAD=$(python3 tools/pad.py "a@60..180/40 b@240..460/50 down@580 a@700..1300/70 $P") FEPOR_WATCHDOG=$(($2*2+30)) \
 FEPOR_GPU_MAP=${MAP-1} nice build/pgo/fepor-queue-test --iso $W/game.rvz --card none --seconds $2 > run/tour/$1.log 2>&1
echo "$1 rc $? keys $(grep -vc '^#' run/tour/$1.keys) $(grep -o 'level: .*' run/tour/$1.log | tail -1) $(grep -oE 'draws=[0-9]*|presents[= ][0-9]*' run/tour/$1.log | tail -2 | tr '\n' ' ')"
