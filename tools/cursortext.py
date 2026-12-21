#!/usr/bin/env python3
# -*- coding: utf-8 -*-
# Quiddre VEK OS 文本光标候选
# (C) 2026 Quiddre (LZM). All Rights Reserved.
import math, sys
from PIL import Image, ImageDraw, ImageFont
import cursorlab as L

S, CELL = L.S, L.CELL
D, WH, AC = L.DARK, L.WHITE, L.ACC

def bar(d, x1, y1, x2, y2, w, col=WH):
    L.seg(d, x1, y1, x2, y2, w + 1.35, D)
    L.seg(d, x1, y1, x2, y2, w, col)

# A 细 I
def tA():
    cx = cy = 16.0
    for yy in (6.0, 26.0):
        bar(d_r[0], cx - 3.4, yy, cx + 3.4, yy, 1.25)
    bar(d_r[0], cx, 6.0, cx, 26.0, 1.25)
    return "A 细 I 形", "横梁 6.8px 线 1.25px"

# B 光柱
def tB():
    cx = 16.0
    d = d_r[0]
    for i in range(6):
        y0 = 4 + i * 4
        a = int(250 * (1 - i / 6.6))
        L.seg(d, cx, y0, cx, y0 + 4.2, 4.0, D)
        L.seg(d, cx, y0, cx, y0 + 4.2, 2.5, (232, 243, 255, a))
    L.dot(d, cx, 4.6, 1.9, AC)
    L.dot(d, cx, 4.6, 0.9, (255, 255, 255, 255))
    return "B 光柱", "2px 竖条 + 顶部亮点"

# C 针形
def tC():
    cx = 16.0
    hot = (cx, 4.4)
    ux, uy = 0.0, 1.0
    nx, ny = -1.0, 0.0
    a, b = 0.62, 0.5
    m = (a / (a + b)) ** a * (b / (a + b)) ** b
    ln, wmax = 22.0, 2.2
    left, right = [], []
    for i in range(57):
        t = i / 56
        pxc = hot[0] + ux * ln * t
        pyc = hot[1] + uy * ln * t
        w = 0.15 if t in (0, 1) else wmax * (t ** a) * ((1 - t) ** b) / m
        left.append((pxc + nx * w, pyc + ny * w))
        right.append((pxc - nx * w, pyc - ny * w))
    poly = [(x * S, y * S) for x, y in left + right[::-1]]
    d_r[0].polygon(poly, fill=WH, outline=D, width=int(0.95 * S))
    L.seg(d_r[0], cx, 7.2, cx, 22.6, 0.9, AC)
    return "C 针形", "竖直柳叶 + accent 芯"

# D I + 中点
def tD():
    cx = cy = 16.0
    for yy in (6.5, 25.5):
        bar(d_r[0], cx - 2.9, yy, cx + 2.9, yy, 1.3)
    bar(d_r[0], cx, 6.5, cx, 25.5, 1.3)
    L.dot(d_r[0], cx, 16.0, 1.7, AC)
    return "D I + 中点", "短横梁 + 段落点珠"

# E 紧凑 I
def tE():
    cx = 16.0
    for yy in (9.5, 22.5):
        bar(d_r[0], cx - 2.6, yy, cx + 2.6, yy, 1.4)
    bar(d_r[0], cx, 9.5, cx, 22.5, 1.4)
    return "E 紧凑 I", "压到 15px 高，不挡字"

def tF():
    cx = 16.0
    for yy in (7.0, 23.0):
        d_r[0].rectangle([(cx - 2.7) * S, (yy - 2.7) * S, (cx + 2.7) * S, (yy + 2.7) * S], fill=D)
        d_r[0].rectangle([(cx - 2.0) * S, (yy - 2.0) * S, (cx + 2.0) * S, (yy + 2.0) * S], fill=WH)
    bar(d_r[0], cx, 7.0, cx, 23.0, 1.35)
    return "F 方头 I", "两头是小方块"

VAR = [tA, tB, tC, tD, tE, tF]
d_r = [None]

def panel(w, h, dark=True):
    im = Image.new("RGB", (w, h)); px = im.load()
    for y in range(h):
        for x in range(w):
            px[x, y] = ((7 + int(8 * x / w), 12 + int(10 * y / h), 22 + int(12 * x / w))
                        if dark else (247 - int(9 * y / h), 249 - int(9 * y / h), 252 - int(9 * y / h)))
    return im

def main(out):
    F, cols = 5, 3
    cw = CELL * F
    pad, pady = 24, 76
    rows = (len(VAR) + cols - 1) // cols
    Wt = pad * 2 + cols * (cw + 16)
    Ht = pady + rows * (cw + 56) + 30
    sh = panel(Wt, Ht, True)
    dr = ImageDraw.Draw(sh)
    ft = ImageFont.truetype("/usr/share/fonts/opentype/noto/NotoSansCJK-Medium.ttc", 21)
    fs = ImageFont.truetype("/usr/share/fonts/opentype/noto/NotoSansCJK-Regular.ttc", 13)
    dr.text((pad, 16), "文本光标 · 6 版改写", font=ft, fill=(228, 239, 252))
    dr.text((pad, 44), "浅色版 · 4x 放大 · 全部居中对称，热点在中心", font=fs, fill=(120, 148, 180))
    for i, fn in enumerate(VAR):
        im = L.new(); d_r[0] = ImageDraw.Draw(im)
        name, desc = fn()
        one = im.resize((CELL, CELL), Image.LANCZOS)
        up = one.resize((cw, cw), Image.LANCZOS)
        x0 = pad + (i % cols) * (cw + 16)
        y0 = pady + (i // cols) * (cw + 56)
        t = panel(cw, cw, True); t.paste(up, (0, 0), up)
        sh.paste(t, (x0, y0))
        dr.rectangle([x0, y0, x0 + cw - 1, y0 + cw - 1], outline=(36, 56, 86))
        dr.text((x0 + 2, y0 + cw + 6), name, font=fs, fill=(206, 224, 244))
        dr.text((x0 + 2, y0 + cw + 24), desc, font=fs, fill=(126, 152, 184))
    dr.text((pad, Ht - 22), "(C) 2026 Quiddre (LZM). All Rights Reserved.", font=fs, fill=(96, 118, 148))
    sh.save(out); print(out, sh.size)

if __name__ == "__main__":
    main(sys.argv[1] if len(sys.argv) > 1 else "/tmp/textcur.png")
