#!/usr/bin/env python3
# -*- coding: utf-8 -*-
# Quiddre VEK OS 光标家族（彗星派生）
# (C) 2026 Quiddre (LZM). All Rights Reserved.
import math, sys
from PIL import Image, ImageDraw, ImageFont
import cursorlab as L

S, CELL = L.S, L.CELL
D, WH, SUB, AC = L.DARK, L.WHITE, L.SUB, L.ACC
AC2 = (127, 227, 255, 255)

def blade(d, hot, ang, ln, wmax, a=0.62, b=0.5, fill=WH, edge=D, ew=0.9, n=56):
    ux, uy = math.cos(ang), math.sin(ang)
    nx, ny = -uy, ux
    m = (a / (a + b)) ** a * (b / (a + b)) ** b
    left, right = [], []
    for i in range(n + 1):
        t = i / n
        cx = hot[0] + ux * ln * t; cy = hot[1] + uy * ln * t
        w = 0.15 if t in (0, 1) else wmax * (t ** a) * ((1 - t) ** b) / m
        left.append((cx + nx * w, cy + ny * w))
        right.append((cx - nx * w, cy - ny * w))
    poly = [(x * S, y * S) for x, y in left + right[::-1]]
    d.polygon(poly, fill=fill, outline=edge, width=max(1, int(ew * S)))

def tri(d, tip, ang, len_, half, fill=WH, edge=D, ew=0.85):
    ux, uy = math.cos(ang), math.sin(ang)
    nx, ny = -uy, ux
    p = [(tip[0], tip[1]),
         (tip[0] - ux * len_ + nx * half, tip[1] - uy * len_ + ny * half),
         (tip[0] - ux * len_ - nx * half, tip[1] - uy * len_ - ny * half)]
    d.polygon([(x * S, y * S) for x, y in p], fill=fill, outline=edge, width=max(1, int(ew * S)))

def W(name):
    im = L.new(); return im, ImageDraw.Draw(im), name

def c01():
    im, d, n = W("正常选择")
    hot = (3.4, 3.4)
    sx, sy = hot[0] + 6.8, hot[1] + 6.8
    for ang, ln, w in ((math.radians(45), 16, 2.9),
                       (math.radians(68), 11, 2.2),
                       (math.radians(22), 11, 2.2)):
        L.taper(d, sx, sy, sx + math.cos(ang) * ln, sy + math.sin(ang) * ln, w, 0.5, AC)
    blade(d, hot, math.radians(45), 13, 2.7, 0.70, 0.40)
    blade(d, (hot[0] + 1.6, hot[1] + 1.6), math.radians(45), 7.2, 0.95, 0.6, 0.42, fill=(255, 255, 255, 255), edge=None)
    L.dot(d, hot[0] + 0.85, hot[1] + 0.85, 0.85, (255, 255, 255, 255))
    return im, n

def c02():
    im, d, n = W("帮助选择")
    hot = (3.0, 3.0)
    sx, sy = hot[0] + 6.2, hot[1] + 6.2
    for ang, ln, w in ((math.radians(45), 13, 2.6), (math.radians(70), 9, 2.0)):
        L.taper(d, sx, sy, sx + math.cos(ang) * ln, sy + math.sin(ang) * ln, w, 0.5, AC)
    blade(d, hot, math.radians(45), 12, 2.5, 0.70, 0.40)
    L.ring(d, 19.2, 19.2, 2.9, 1.0, AC, edge=D, ew=0.8)
    L.dot(d, 19.2, 19.2, 0.85, AC)
    return im, n

def c03():
    im, d, n = W("后台运行")
    hot = (3.4, 3.4)
    sx, sy = hot[0] + 6.8, hot[1] + 6.8
    for ang, ln, w in ((math.radians(45), 15, 2.7), (math.radians(68), 10, 2.1), (math.radians(22), 10, 2.1)):
        L.taper(d, sx, sy, sx + math.cos(ang) * ln, sy + math.sin(ang) * ln, w, 0.5, AC)
    blade(d, hot, math.radians(45), 13, 2.7, 0.70, 0.40)
    L.dot(d, 18.6, 18.6, 1.6, AC2)
    L.dot(d, 18.6, 18.6, 0.8, (255, 255, 255, 255))
    return im, n

def c04():
    im, d, n = W("忙碌")
    cx = cy = 15.0
    # 断环 280°，开口处一颗转动的亮珠
    L.arc(d, cx, cy, 8.6, 3.0, 130, 410, D)
    L.arc(d, cx, cy, 8.6, 1.5, 130, 410, WH)
    L.dot(d, cx + math.cos(math.radians(50)) * 8.6, cy + math.sin(math.radians(50)) * 8.6, 2.3, AC)
    L.dot(d, cx + math.cos(math.radians(50)) * 8.6, cy + math.sin(math.radians(50)) * 8.6, 1.1, (255, 255, 255, 255))
    L.dot(d, cx, cy, 1.6, AC)
    return im, n

def c05():
    im, d, n = W("精确选择")
    cx = cy = 15.0
    for ang in (0, 90, 180, 270):
        r = math.radians(ang)
        ux, uy = math.cos(r), math.sin(r)
        L.seg(d, cx + ux * 4.2, cy + uy * 4.2, cx + ux * 11.5, cy + uy * 11.5, 2.6, D)
        L.seg(d, cx + ux * 4.2, cy + uy * 4.2, cx + ux * 11.5, cy + uy * 11.5, 1.25, WH)
    L.dot(d, cx, cy, 1.5, AC)
    return im, n

def c06():
    im, d, n = W("文本选择")
    cx = cy = 15.0
    for yy in (5.0, 25.0):
        L.seg(d, cx - 4.4, yy, cx + 4.4, yy, 2.6, D)
        L.seg(d, cx - 4.4, yy, cx + 4.4, yy, 1.3, WH)
    L.seg(d, cx, 5.0, cx, 25.0, 2.6, D)
    L.seg(d, cx, 5.0, cx, 25.0, 1.3, WH)
    return im, n

def c07():
    im, d, n = W("手写")
    hot = (4.0, 4.0)
    blade(d, hot, math.radians(45), 19, 2.1, 0.42, 0.55)
    d.polygon([(x * S, y * S) for x, y in ((4.0, 4.0), (8.2, 6.4), (6.4, 8.2))], fill=D)
    L.ring(d, 18.2, 18.2, 2.2, 1.0, AC, edge=D, ew=0.7)
    return im, n

def c08():
    im, d, n = W("不可用")
    hot = (3.6, 3.6)
    sx, sy = hot[0] + 6.4, hot[1] + 6.4
    for ang, ln, w in ((math.radians(45), 13, 2.5), (math.radians(70), 9, 1.9)):
        L.taper(d, sx, sy, sx + math.cos(ang) * ln, sy + math.sin(ang) * ln, w, 0.5, (128, 138, 152, 200))
    blade(d, hot, math.radians(45), 12, 2.5, 0.70, 0.40, fill=(198, 205, 216, 255))
    L.seg(d, 3.2, 21.4, 21.4, 3.2, 4.0, D)
    L.seg(d, 3.2, 21.4, 21.4, 3.2, 2.4, (240, 112, 108, 255))
    return im, n

def c_resize(kind):
    im, d, n = W(kind[0])
    cx = cy = 15.0
    ang = kind[1]
    half = 8.6
    ux, uy = math.cos(ang), math.sin(ang)
    L.seg(d, cx - ux * half, cy - uy * half, cx + ux * half, cy + uy * half, 3.0, D)
    L.seg(d, cx - ux * half, cy - uy * half, cx + ux * half, cy + uy * half, 1.55, WH)
    tri(d, (cx + ux * 12.0, cy + uy * 12.0), ang, 4.6, 3.7)
    tri(d, (cx - ux * 12.0, cy - uy * 12.0), ang + math.pi, 4.6, 3.7)
    return im, n

def c09(): return c_resize(("垂直调整大小", math.radians(90)))
def c10(): return c_resize(("水平调整大小", 0.0))
def c11(): return c_resize(("对角调整 1", math.radians(45)))
def c12(): return c_resize(("对角调整 2", math.radians(135)))

def c13():
    im, d, n = W("移动")
    cx = cy = 15.0
    for ang in (math.radians(90), math.radians(270), 0.0, math.radians(180)):
        ux, uy = math.cos(ang), math.sin(ang)
        L.seg(d, cx, cy, cx + ux * 8.6, cy + uy * 8.6, 2.6, D)
        L.seg(d, cx, cy, cx + ux * 8.6, cy + uy * 8.6, 1.25, WH)
        tri(d, (cx + ux * 12.2, cy + uy * 12.2), ang, 4.0, 3.0)
    L.dot(d, cx, cy, 1.7, AC)
    return im, n

def c14():
    im, d, n = W("候选")
    cx = 15.0
    # 向上的箭：杆 + 三角头 + 底部一道横杠
    L.seg(d, cx, 9.0, cx, 22.0, 3.2, D)
    L.seg(d, cx, 9.0, cx, 22.0, 1.7, WH)
    tri(d, (cx, 2.6), math.radians(270), 7.2, 5.0, ew=0.9)
    L.seg(d, cx - 5.0, 23.4, cx + 5.0, 23.4, 3.2, D)
    L.seg(d, cx - 5.0, 23.4, cx + 5.0, 23.4, 1.7, WH)
    return im, n

def c15():
    im, d, n = W("链接选择")
    d.rounded_rectangle([7.0 * S, 12.4 * S, 17.4 * S, 24.2 * S], radius=3.2 * S, fill=WH, outline=D, width=int(0.9 * S))
    d.rounded_rectangle([9.2 * S, 2.4 * S, 12.2 * S, 15.6 * S], radius=1.5 * S, fill=WH, outline=D, width=int(0.9 * S))
    d.rounded_rectangle([4.4 * S, 14.0 * S, 8.4 * S, 17.0 * S], radius=1.5 * S, fill=WH, outline=D, width=int(0.9 * S))
    L.dot(d, 10.7, 4.4, 0.85, AC)
    return im, n

ALL = [c01, c02, c03, c04, c05, c06, c07, c08, c09, c10, c11, c12, c13, c14, c15]

def panel(w, h, dark=True):
    im = Image.new("RGB", (w, h)); px = im.load()
    for y in range(h):
        for x in range(w):
            if dark:
                px[x, y] = (7 + int(8 * x / w), 12 + int(10 * y / h), 22 + int(12 * x / w))
            else:
                v = 247 - int(9 * y / h); px[x, y] = (v, v + 2, v + 5)
    return im

def main(out):
    F, cols = 4, 4
    cw = CELL * F
    padx, pady = 24, 78
    rows = (len(ALL) + cols - 1) // cols
    Wt = padx * 2 + cols * (cw + 16)
    Ht = pady + rows * (cw + 54) + 28
    sh = panel(Wt, Ht, True)
    d = ImageDraw.Draw(sh)
    ft = ImageFont.truetype("/usr/share/fonts/opentype/noto/NotoSansCJK-Medium.ttc", 21)
    fs = ImageFont.truetype("/usr/share/fonts/opentype/noto/NotoSansCJK-Regular.ttc", 14)
    d.text((padx, 16), "Quiddre VEK OS 光标家族 · 彗星派生 15 态", font=ft, fill=(228, 239, 252))
    d.text((padx, 44), "浅色版（深色模式用）· 每格 4x 放大", font=fs, fill=(120, 148, 180))
    for i, fn in enumerate(ALL):
        im, name = fn()
        one = im.resize((CELL, CELL), Image.LANCZOS)
        up = one.resize((cw, cw), Image.LANCZOS)
        cx0 = padx + (i % cols) * (cw + 16)
        cy0 = pady + (i // cols) * (cw + 54)
        tile = panel(cw, cw, True); tile.paste(up, (0, 0), up)
        sh.paste(tile, (cx0, cy0))
        d.rectangle([cx0, cy0, cx0 + cw - 1, cy0 + cw - 1], outline=(36, 56, 86))
        d.text((cx0 + 2, cy0 + cw + 8), "%02d %s" % (i + 1, name), font=fs, fill=(176, 198, 224))
    d.text((padx, Ht - 22), "(C) 2026 Quiddre (LZM). All Rights Reserved.", font=fs, fill=(96, 118, 148))
    sh.save(out); print(out, sh.size)

if __name__ == "__main__":
    main(sys.argv[1] if len(sys.argv) > 1 else "/tmp/family.png")
