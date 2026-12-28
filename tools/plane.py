"""plane.py RAM OUT.png ADDR WxH [ADDR WxH ...]: I8 textures of a memory dump, one beside the other."""
import sys
from collections import Counter
from PIL import Image
ram = open(sys.argv[1], 'rb').read(); ims = []
for a, wh in zip(sys.argv[3::2], sys.argv[4::2]):
    a = int(a, 16) & 0x1ffffff; w, h = map(int, wh.split('x')); out = bytearray(w * h)
    for y in range(h):
        for bx in range(w // 8):
            s = a + (y // 4) * w * 4 + bx * 32 + (y % 4) * 8; out[y * w + bx * 8:y * w + bx * 8 + 8] = ram[s:s + 8]
    c = Counter(out); print(hex(a), wh, 'min', min(out), 'max', max(out), 'mean', round(sum(out) / len(out), 1), 'common', c.most_common(4))
    ims.append(Image.frombytes('L', (w, h), bytes(out)))
W = sum(i.width for i in ims); full = Image.new('L', (W, max(i.height for i in ims))); x = 0
for i in ims: full.paste(i, (x, 0)); x += i.width
full.save(sys.argv[2])
