#!/bin/bash
# level.sh NAME LEVEL SECONDS EVERY PAD: free skate in a level (nj, ny...) on the PC. PAD counts frames from
# the moment the skater can move, written as L30: "bL30+20 yL53+6" (see tools/pad.py for the rest).
P=$(python3 -c "
import re,sys
print(re.sub(r'L(\d+)(?:\.\.(\d+))?',lambda m:'@'+str(100000+int(m[1]))+('..'+str(100000+int(m[2])) if m[2] else ''),sys.argv[1]))" "$5")
FEPOR_DUMP_LEVEL=1 FEPOR_LEVEL=$2 FEPOR_SKIP=2 SPEED=${SPEED:-1500} LAST=${LAST:-1} exec "$(dirname "$0")/run.sh" "$1" "$3" "$4" \
  "$(python3 "$(dirname "$0")/pad.py" "a@60..180/40 b@240..460/50 down@580 a@700..1300/70 $P")"
