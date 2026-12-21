#!/usr/bin/env python3
# -*- coding: utf-8 -*-
# Quiddre VEK OS 光标样式试验台 v2
# (C) 2026 Quiddre (LZM). All Rights Reserved.
# 渲染流程和内核里一致：先在 1x 光栅上成图，再放大观察。
import math, sys
from PIL import Image, ImageDraw, ImageFont

S = 16            # 超采样倍数（最终缩到 1x 做抗锯齿）
CELL = 32
DARK = (5, 12, 24, 255)
WHITE = (238, 245, 255, 255)
SUB = (146, 184, 228, 255)
ACC = (90, 169, 255, 255)
ACC2 = (127, 227, 255, 255)

def box(cx, cy, r):
    return [cx - r, cy - r, cx + r, cy + r]

def sb(b):
    return [v * S for v in b]

def new():
    return Image.new("RGBA", (CELL * S, CELL * S), (0, 0, 0, 0))

def blade(d, hot, L, wmax, a=0.45, b=0.60, n=64, fill=WHITE, edge=DARK, ew=1.15):
    hx, hy = hot
    ux = uy = 1 / math.sqrt(2)
    m = (a / (a + b)) ** a * (b / (a + b)) ** b
    left, right = [], []
    for i in range(n + 1):
        t = i / n
        cxx = hx + ux * L * t
        cyy = hy + uy * L * t
        w = 0.15 if t in (0, 1) else wmax * (t ** a) * ((1 - t) ** b) / m
        left.append((cxx - uy * w, cyy + ux * w))
        right.append((cxx + uy * w, cyy - ux * w))
    poly = [(x * S, y * S) for x, y in left + right[::-1]]
    if edge:
        d.polygon(poly, fill=edge, outline=edge, width=max(1, int(ew * S)))
    if fill:
        d.polygon(poly, fill=fill)

def ring(d, cx, cy, r, w, col, edge=None, ew=1.0):
    if edge:
        d.ellipse(sb(box(cx, cy, r)), outline=edge, width=max(1, int((w + ew * 2) * S)))
    d.ellipse(sb(box(cx, cy, r)), outline=col, width=max(1, int(w * S)))

def arc(d, cx, cy, r, w, a0, a1, col):
    d.arc(sb(box(cx, cy, r)), a0, a1, fill=col, width=max(1, int(w * S)))

def dot(d, cx, cy, r, col):
    d.ellipse(sb(box(cx, cy, r)), fill=col)

def seg(d, x1, y1, x2, y2, w, col):
    d.line([(x1 * S, y1 * S), (x2 * S, y2 * S)], fill=col, width=max(1, int(w * S)), joint="curve")

def taper(d, x1, y1, x2, y2, w1, w2, col, steps=16):
    for i in range(steps):
        t0, t1 = i / steps, (i + 1) / steps
        ax, ay = x1 + (x2 - x1) * t0, y1 + (y2 - y1) * t0
        bx, by = x1 + (x2 - x1) * t1, y1 + (y2 - y1) * t1
        w = max(0.35, w1 + (w2 - w1) * t0)
        seg(d, ax, ay, bx, by, w, col)

# ---------------- 01 棱针 ----------------
def c_needle():
    im = new(); d = ImageDraw.Draw(im)
    hot = (3.2, 3.2)
    blade(d, hot, 23.5, 2.75, a=0.50, b=0.72, edge=(70, 150, 240, 60), ew=1.8, fill=None)
    blade(d, hot, 23.5, 2.60, a=0.50, b=0.72, edge=DARK, ew=0.85, fill=WHITE)
    blade(d, (hot[0] + 1.1, hot[1] + 1.1), 17.5, 0.72, a=0.50, b=0.72, edge=None, fill=ACC)
    dot(d, hot[0] + 0.9, hot[1] + 0.9, 0.7, (255, 255, 255, 255))
    ring(d, 19.9, 19.9, 2.35, 1.05, ACC, edge=DARK, ew=0.75)
    dot(d, 19.9, 19.9, 0.65, WHITE)
    return im, "01 棱针 Vek Needle", "45° 柳叶玻璃棱，针尖落点；尾端穿一枚空心珠"

# ---------------- 02 环准星 ----------------
def c_halo():
    im = new(); d = ImageDraw.Draw(im)
    cx = cy = 15.0
    ring(d, cx, cy, 9.6, 1.1, WHITE, edge=DARK, ew=0.85)
    ring(d, cx, cy, 6.0, 1.9, ACC, edge=DARK, ew=0.6)
    dot(d, cx, cy, 2.0, (255, 255, 255, 255))
    return im, "02 靶心 Target", "三层同心环：细外环 + 粗亮环 + 中心点"

# ---------------- 03 彗星 ----------------
def c_comet():
    im = new(); d = ImageDraw.Draw(im)
    hot = (3.4, 3.4)
    ux = uy = 1 / math.sqrt(2)
    sx, sy = hot[0] + ux * 9.0, hot[1] + uy * 9.0
    for ang, L, w in ((0, 15.0, 3.0), (22, 10.5, 2.3), (-22, 10.5, 2.3)):
        r = math.radians(45 + ang)
        taper(d, sx, sy, sx + math.cos(r) * L, sy + math.sin(r) * L, w, 0.5, ACC)
    blade(d, hot, 11.5, 3.0, a=0.72, b=0.38, edge=DARK, ew=0.9, fill=WHITE)
    dot(d, hot[0] + 0.8, hot[1] + 0.8, 0.7, (255, 255, 255, 255))
    return im, "03 彗星 Comet", "尖头拖三条锥形羽尾，最有动势"

# ---------------- 04 抓取点 ----------------
def c_tally():
    im = new(); d = ImageDraw.Draw(im)
    cx = cy = 6.8
    for ang in (0, 90, 180, 270):
        r = math.radians(ang)
        ux, uy = math.cos(r), math.sin(r)
        seg(d, cx + ux * 2.6, cy + uy * 2.6, cx + ux * 7.0, cy + uy * 7.0, 2.6, DARK)
        seg(d, cx + ux * 2.6, cy + uy * 2.6, cx + ux * 7.0, cy + uy * 7.0, 1.35, WHITE)
    seg(d, cx + 1.7, cy + 1.7, 19.4, 19.4, 2.6, DARK)
    seg(d, cx + 1.7, cy + 1.7, 19.4, 19.4, 1.25, ACC)
    ring(d, 21.2, 21.2, 2.8, 1.15, WHITE, edge=DARK, ew=1.05)
    dot(d, cx, cy, 1.8, (255, 255, 255, 255))
    return im, "04 抓取点 Tally", "十字须 + 斜牵索 + 空心方框，像 CAD 抓取标"

# ---------------- 05 罗盘 ----------------
def c_compass():
    im = new(); d = ImageDraw.Draw(im)
    cx = cy = 15.2
    arc(d, cx, cy, 9.0, 2.9, 112, 292, DARK)
    arc(d, cx, cy, 9.0, 1.5, 112, 292, WHITE)
    for ang in (112, 292):
        r = math.radians(ang)
        ex, ey = cx + math.cos(r) * 9.0, cy + math.sin(r) * 9.0
        dot(d, ex, ey, 1.45, DARK); dot(d, ex, ey, 0.75, WHITE)
    # 指针
    a = math.radians(-50)
    seg(d, cx, cy, cx + math.cos(a) * 6.8, cy + math.sin(a) * 6.8, 2.2, DARK)
    seg(d, cx, cy, cx + math.cos(a) * 6.8, cy + math.sin(a) * 6.8, 1.15, ACC)
    dot(d, cx + math.cos(a) * 7.9, cy + math.sin(a) * 7.9, 1.9, ACC)
    dot(d, cx + math.cos(a) * 7.9, cy + math.sin(a) * 7.9, 1.0, (240, 250, 255, 255))
    ring(d, cx, cy, 2.6, 1.0, ACC, edge=DARK, ew=0.6)
    dot(d, cx, cy, 1.7, (255, 255, 255, 255))
    return im, "05 罗盘 Compass", "开口环 + 侧向指针，像仪表，方向感最强"

VERSIONS = [c_needle, c_halo, c_comet, c_tally, c_compass]

def bg(w, h, light=False):
    im = Image.new("RGB", (w, h))
    px = im.load()
    for y in range(h):
        for x in range(w):
            if light:
                v = 246 - int(9 * y / h)
                px[x, y] = (v, v + 2, v + 5)
            else:
                px[x, y] = (6 + int(7 * x / w), 10 + int(9 * y / h), 18 + int(11 * x / w))
    return im

def main(out):
    F = 6
    lab_w, pad = 316, 22
    cell = CELL * F
    row_h = cell + 34
    Wt = lab_w + pad * 4 + cell * 2 + 62
    Ht = row_h * len(VERSIONS) + 66
    sheet = bg(Wt, Ht, False)
    dr = ImageDraw.Draw(sheet)
    ft = ImageFont.truetype("/usr/share/fonts/opentype/noto/NotoSansCJK-Medium.ttc", 21)
    fs = ImageFont.truetype("/usr/share/fonts/opentype/noto/NotoSansCJK-Regular.ttc", 14)
    dr.text((pad, 16), "Quiddre VEK OS 光标候选 · 5 版", font=ft, fill=(228, 239, 252))
    dr.text((pad, 44), "左：深底 6x　　中：浅底 6x　　右：实际大小 1x", font=fs, fill=(120, 148, 180))

    for idx, fn in enumerate(VERSIONS):
        im, name, desc = fn()
        one = im.resize((CELL, CELL), Image.LANCZOS)
        y0 = 68 + idx * row_h
        dr.text((pad, y0 + 62), name, font=ft, fill=(228, 239, 252))
        dr.text((pad, y0 + 94), desc, font=fs, fill=(132, 160, 194))
        up = one.resize((cell, cell), Image.LANCZOS)
        # 深底
        x1 = lab_w + pad
        tile = bg(cell, cell, False); tile.paste(up, (0, 0), up)
        sheet.paste(tile, (x1, y0 + 4)); dr.rectangle([x1, y0 + 4, x1 + cell - 1, y0 + 3 + cell], outline=(34, 54, 84))
        # 浅底
        x2 = x1 + cell + pad
        tile2 = bg(cell, cell, True); tile2.paste(up, (0, 0), up)
        sheet.paste(tile2, (x2, y0 + 4)); dr.rectangle([x2, y0 + 4, x2 + cell - 1, y0 + 3 + cell], outline=(34, 54, 84))
        # 1x
        x3 = x2 + cell + pad
        t3 = bg(CELL + 16, CELL + 16, False); t3.paste(one, (8, 8), one)
        sheet.paste(t3, (x3, y0 + cell // 2 - 24))
        dr.rectangle([x3, y0 + cell // 2 - 24, x3 + CELL + 15, y0 + cell // 2 - 9 + CELL], outline=(34, 54, 84))
    dr.text((pad, Ht - 26), "(C) 2026 Quiddre (LZM). All Rights Reserved.", font=fs, fill=(92, 114, 144))
    sheet.save(out)
    print(out, sheet.size)

if __name__ == "__main__":
    main(sys.argv[1] if len(sys.argv) > 1 else "/tmp/cursors.png")
