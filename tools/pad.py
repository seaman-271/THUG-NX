# pad.py "a@200..2400/60 start@3000 down@3100": a pad script with repeats, for FEPOR_PAD
import re, sys
out = []
for w in sys.argv[1].split():
    m = re.fullmatch(r'(.+)@(\d+)\.\.(\d+)/(\d+)(\+\d+)?', w)
    out += [f'{m[1]}@{t}{m[5] or "+6"}' for t in range(int(m[2]), int(m[3]), int(m[4]))] if m else [w]
print(','.join(out))
