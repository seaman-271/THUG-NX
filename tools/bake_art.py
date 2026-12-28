#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Draw what replaces the GameCube controller in two loading pictures, and the icon for the Home menu.

Writes switch/render/loading_art.h (.png files to lay over the pictures) and switch/icon.jpg. Run by hand when
they change. Everything is drawn here: nothing comes from the game. Needs Pillow and Open Sans (OFL 1.1).
"""
import io
import math
import os
import random
import sys
from PIL import Image, ImageDraw, ImageFilter, ImageFont
import bake_buttons as bb

HERE = os.path.dirname(os.path.abspath(__file__))
W, H = 853, 448  # the pictures are 640 wide and stretched to 16:9
Z = 3
FONT = "/usr/share/fonts/TTF/OpenSans-CondensedExtraBold.ttf"
BLUE, LINE = (122, 200, 240), (206, 84, 52)
BODY, RIM, LIGHT, DARK = (56, 58, 66), (120, 126, 138), (232, 234, 240), (28, 29, 34)


def font(size):
    return ImageFont.truetype(FONT, int(size * Z))


class Page:
    def __init__(self):
        self.im = Image.new("RGBA", (W * Z, H * Z))
        self.d = ImageDraw.Draw(self.im)

    def disc(self, x, y, r, fill):
        self.d.ellipse([(x - r) * Z, (y - r) * Z, (x + r) * Z, (y + r) * Z], fill=fill)

    def box(self, x0, y0, x1, y1, r, fill, corners=None):
        self.d.rounded_rectangle([x0 * Z, y0 * Z, x1 * Z, y1 * Z], r * Z, fill=fill, corners=corners)

    def text(self, x, y, text, size, fill, anchor="mm", edge=0):
        self.d.text((x * Z, y * Z), text, font=font(size), fill=fill, anchor=anchor, stroke_width=int(edge * Z), stroke_fill=(0, 0, 0))

    def button(self, x, y, r, letter):
        self.disc(x, y, r + 1.5, DARK)
        self.disc(x, y, r, (78, 81, 91))
        self.text(x, y - .5, letter, r * 1.35, LIGHT)

    def stick(self, x, y, r):
        for k, c in ((1, DARK), (.86, (74, 77, 87)), (.66, (52, 54, 62)), (.58, (92, 96, 107))):
            self.disc(x, y, r * k, c)

    def sign(self, x, y, plus):
        self.box(x - 6, y - 1.6, x + 6, y + 1.6, 1, LIGHT)
        if plus:
            self.box(x - 1.6, y - 6, x + 1.6, y + 6, 1, LIGHT)

    def cell(self, image, x, y, size):
        n = int(size * Z)
        self.im.alpha_composite(image.resize((n, n), Image.Resampling.LANCZOS), (int(x * Z - n / 2), int(y * Z - n / 2)))


def smooth(points, n=12):
    out = []
    k = len(points)
    for i in range(k):
        p0, p1, p2, p3 = (points[(i + j - 1) % k] for j in range(4))
        for step in range(n):
            t = step / n
            out.append(tuple(.5 * (2 * b + (c - a) * t + (2 * a - 5 * b + 4 * c - d) * t * t + (3 * b - a - 3 * c + d) * t ** 3) * Z
                             for a, b, c, d in zip(p0, p1, p2, p3)))
    return out


def pro(p):
    cx = 427
    half = [(0, 128), (62, 126), (104, 124), (138, 138), (158, 190), (172, 262), (168, 312), (146, 326), (122, 306), (98, 268), (50, 258), (0, 258)]
    shape = [(cx + x, y) for x, y in half] + [(cx - x, y) for x, y in reversed(half[1:-1])]
    for s in (-1, 1):  # L and R
        a, b = sorted((cx + s * 52, cx + s * 128))
        p.box(a, 114, b, 142, 12, RIM)
        p.box(a + 2, 116, b - 2, 142, 10, (86, 90, 101))
        p.text(cx + s * 92, 121.5, "L" if s < 0 else "R", 9, LIGHT)
    p.d.polygon(smooth(shape), fill=RIM)
    p.d.polygon(smooth([(cx + (x - cx) * .985, 200 + (y - 200) * .975) for x, y in shape]), fill=BODY)
    p.stick(335, 178, 25)
    p.stick(474, 230, 25)
    p.box(371, 208, 389, 256, 3, DARK)
    p.box(356, 223, 404, 241, 3, DARK)
    p.box(373, 210, 387, 254, 2, (78, 81, 91))
    p.box(358, 225, 402, 239, 2, (78, 81, 91))
    for x, y, l in ((544, 178, "A"), (520, 201, "B"), (520, 155, "X"), (496, 178, "Y")):
        p.button(x, y, 11.5, l)
    p.sign(392, 158, False)
    p.sign(462, 158, True)
    p.disc(446, 184, 6, DARK), p.disc(446, 184, 4, (92, 96, 107))
    p.box(403, 179, 413, 189, 2, DARK)
    return dict(L=(322, 118), R=(532, 118), LS=(320, 178), PAD_H=(360, 232), PAD_V=(380, 252), A=(556, 178), B=(528, 210), X=(526, 146),
                Y=(505, 170), RS=(488, 246), PLUS=(462, 158))


def joycons(p):
    for s, (x0, colour, rim) in enumerate(((318, (36, 160, 206), (126, 212, 240)), (446, (222, 72, 66), (250, 150, 140)))):
        x1 = x0 + 90
        round_side = ("top_left", "bottom_left") if s == 0 else ("top_right", "bottom_right")
        corners = tuple(c in round_side for c in ("top_left", "top_right", "bottom_right", "bottom_left"))
        rail = (x1, x1 + 6) if s == 0 else (x0 - 6, x0)
        p.box(rail[0], 134, rail[1], 326, 2, DARK)
        p.box(x0 + 8 * (s == 0), 113, x1 - 8 * (s == 1), 166, 24, DARK, corners)
        p.box(x0, 118, x1, 334, 40, rim, corners)
        p.box(x0 + 2, 120, x1 - 2, 332, 38, colour, corners)
        p.text(x0 + (52 if s == 0 else 38), 116.5, "LR"[s], 8, LIGHT)
    p.stick(361, 180, 23)
    p.stick(493, 254, 23)
    for x, y, t in ((361, 232, 0), (361, 276, 2), (339, 254, 3), (383, 254, 1)):
        p.disc(x, y, 12, DARK), p.disc(x, y, 10.5, (78, 81, 91))
        a = [(0, -6), (5.5, 4), (-5.5, 4)]
        for _ in range(t):
            a = [(-v, u) for u, v in a]
        p.d.polygon([((x + u) * Z, (y + v) * Z) for u, v in a], fill=LIGHT)
    for x, y, l in ((515, 180, "A"), (493, 202, "B"), (493, 158, "X"), (471, 180, "Y")):
        p.button(x, y, 10.5, l)
    p.sign(393, 136, False)
    p.sign(462, 136, True)
    p.box(386, 298, 397, 309, 2, DARK)
    p.disc(463, 304, 6.5, DARK), p.disc(463, 304, 4.5, (92, 96, 107))
    return dict(L=(352, 116), R=(502, 116), LS=(344, 180), PAD_H=(330, 254), PAD_V=(361, 286), A=(525, 180), B=(502, 210), X=(500, 149),
                Y=(479, 172), RS=(508, 268), PLUS=(462, 136))


def label(p, x, y, text, side, *targets):
    lines = text.split("\n")
    size, step = 17, 18
    w = max(p.d.textlength(t, font=font(size)) for t in lines) / Z
    for tx, ty in targets:
        x0 = x + (w + 7 if side == "l" else -w - 7)
        for width, c in ((4.5, (0, 0, 0)), (2.4, LINE)):
            p.d.line([x0 * Z, y * Z, tx * Z, ty * Z], fill=c, width=int(width * Z))
        p.disc(tx, ty, 3.6, (0, 0, 0)), p.disc(tx, ty, 2.6, LINE)
    for i, t in enumerate(lines):
        p.text(x, y + (i - (len(lines) - 1) / 2) * step, t, size, BLUE, "lm" if side == "l" else "rm", 1.6)


def controls(draw):
    p = Page()
    at = draw(p)
    halo = Image.new("RGBA", p.im.size, (90, 200, 240, 0))
    halo.putalpha(p.im.getchannel("A").filter(ImageFilter.GaussianBlur(9 * Z)).point(lambda v: int(v * .75)))
    art, p.im = p.im, halo
    p.im.alpha_composite(art)
    p.d = ImageDraw.Draw(p.im)
    p.text(427, 88, "PRESS + TO OPEN THE PARK EDITOR MENU", 15, (222, 226, 232), edge=1.6)
    left, right = 62, 806
    label(p, left, 150, "RAISE GROUND", "l", at["L"])
    label(p, left, 194, "MOVE PIECE\nBRAKE / LEAN", "l", at["LS"])
    label(p, left, 248, "CHANGE PIECE IN SET", "l", at["PAD_H"])
    label(p, left, 298, "CHANGE SET OF PIECES", "l", at["PAD_V"])
    label(p, right, 150, "LOWER GROUND", "r", at["R"])
    label(p, right, 184, "ROTATE PIECE", "r", at["X"], at["Y"])
    label(p, right, 218, "PLACE PIECE", "r", at["A"])
    label(p, right, 254, "DELETE PIECE", "r", at["B"])
    label(p, right, 298, "MOVE CAMERA", "r", at["RS"])
    for x, key, what in ((left, "L", "ZOOM IN"), (right - 158, "R", "ZOOM OUT")):
        p.cell(bb.shoulder(key), x + 14, 114, 27)
        p.text(x + 36, 113, "+", 17, LIGHT, edge=1.6)
        p.cell(bb.stick("L", press=True), x + 58, 114, 27)
        p.text(x + 78, 114, what, 17, BLUE, "lm", 1.6)
    return p.im.resize((640, H), Image.Resampling.LANCZOS)  # loading_art.cpp draws the background


def trick():
    """Only the A button in the text."""
    p = Page()
    p.disc(175 * W / 640, 149, 14.5, (8, 26, 48, 255))
    p.cell(bb.face("A"), 175 * W / 640, 149, 25)
    return p.im.resize((640, H), Image.Resampling.LANCZOS)


def icon():
    n, k = 256, 4
    im = Image.new("RGB", (n, n))
    to = im.load()
    for y in range(n):
        for x in range(n):
            glow = math.exp(-(((x - 128) / 120) ** 2 + ((y - 104) / 90) ** 2))
            to[x, y] = (int(14 + 150 * glow), int(12 + 26 * glow), int(16 + 22 * glow))
    im = im.resize((n * k, n * k), Image.Resampling.BICUBIC)
    d = ImageDraw.Draw(im)
    rng = random.Random(7)
    for _ in range(46):  # scratches
        a, b, l = rng.uniform(-20, 270), rng.uniform(-20, 270), rng.uniform(20, 120)
        d.line([a * k, b * k, (a + l) * k, (b - l * .32) * k], fill=(rng.randrange(26, 74),) * 3, width=rng.randrange(1, 5))
    # A skateboard on its tail, from the side.
    board = Image.new("RGBA", im.size)
    b = ImageDraw.Draw(board)
    deck = [(30, 116), (48, 131), (62, 134), (194, 134), (208, 131), (226, 116)]
    for off, width, c in ((0, 15, (12, 12, 14)), (0, 10, (238, 232, 220)), (3, 4, (212, 62, 44))):
        pts = [(u * k, (v + off) * k) for u, v in deck]
        b.line(pts, fill=c, width=width * k, joint="curve")
        for q in (pts[0], pts[-1]):
            b.ellipse([q[0] - width * k / 2, q[1] - width * k / 2, q[0] + width * k / 2, q[1] + width * k / 2], fill=c)
    for u in (78, 178):
        b.polygon([((u - 13) * k, 141 * k), ((u + 13) * k, 141 * k), ((u + 5) * k, 156 * k), ((u - 5) * k, 156 * k)], fill=(150, 154, 164))
        for r, c in ((15, (12, 12, 14)), (12, (244, 206, 70)), (5, (60, 60, 66))):
            b.ellipse([(u - r) * k, (160 - r) * k, (u + r) * k, (160 + r) * k], fill=c)
    board = board.rotate(24, Image.Resampling.BICUBIC, center=(128 * k, 140 * k), translate=(0, -46 * k))
    im.paste(board, (0, 0), board)
    # The letters, leaning like the ride.
    word = Image.new("RGBA", im.size)
    w = ImageDraw.Draw(word)
    f = ImageFont.truetype(FONT, 104 * k)
    w.text((128 * k, 205 * k), "THUG", font=f, anchor="mm", fill=(246, 244, 238), stroke_width=6 * k, stroke_fill=(12, 12, 14))
    word = word.transform(word.size, Image.Transform.AFFINE, (1, .16, -.16 * 205 * k, 0, 1, 0), Image.Resampling.BICUBIC)
    im.paste(word, (0, 0), word)
    d = ImageDraw.Draw(im)
    d.rectangle([0, 246 * k, n * k, n * k], fill=(196, 46, 34))
    return im.resize((n, n), Image.Resampling.LANCZOS)


def main():
    out = os.path.join(HERE, "..", "switch")
    with open(os.path.join(out, "render", "loading_art.h"), "w") as f:
        f.write("// Made by tools/bake_art.py: .png files of 640x448. Letters: Open Sans (OFL 1.1).\n#pragma once\n\n#include <cstdint>\n\nnamespace fepor_nx {\n\n")
        for name, im in (("kEditorPro", controls(pro)), ("kEditorJoyCon", controls(joycons)), ("kTrick", trick())):
            data = io.BytesIO()
            im.quantize(256, method=Image.Quantize.FASTOCTREE).save(data, "PNG", optimize=True)
            data = data.getvalue()
            print(name, len(data), "bytes")
            f.write("inline constexpr uint8_t %s[] = {\n" % name)
            for i in range(0, len(data), 24):
                f.write("    " + ",".join(str(b) for b in data[i:i + 24]) + ",\n")
            f.write("};\n")
            if len(sys.argv) > 1:
                im.save(os.path.join(sys.argv[1], name + ".png"))
        f.write("\n}  // namespace fepor_nx\n")
    icon().save(os.path.join(out, "icon.jpg"), quality=92, subsampling=0)


main()
