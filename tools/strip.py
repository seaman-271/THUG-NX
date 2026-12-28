"""strip.py OUT RUN:from:to:step …: one row of ten small frames for each, to look at a run quickly."""
import os, sys
from PIL import Image, ImageDraw
root = os.path.join(os.path.dirname(os.path.abspath(__file__)), '..', 'run')
rows = []
for a in sys.argv[2:]:
    r, lo, hi, st = a.split(':')
    fs = list(range(int(lo), int(hi), int(st)))
    rows += [(r, fs[i:i + 10]) for i in range(0, len(fs), 10)]
W, H = 190, 142
im = Image.new('RGB', (W * 10, (H + 12) * len(rows)))
d = ImageDraw.Draw(im)
for y, (r, fs) in enumerate(rows):
    for x, f in enumerate(fs):
        p = f'{root}/{r}/fr/frame_{f:05d}.ppm'
        if os.path.exists(p): im.paste(Image.open(p).resize((W, H)), (x * W, y * (H + 12) + 12))
        d.text((x * W + 2, y * (H + 12)), f'{r} {f}', fill='yellow')
im.save(sys.argv[1])
