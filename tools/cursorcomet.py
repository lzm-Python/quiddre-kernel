#!/usr/bin/env python3
# -*- coding: utf-8 -*-
# Quiddre VEK OS 光标 · 彗星 Comet 双配色
# (C) 2026 Quiddre (LZM). All Rights Reserved.
import math, sys
from PIL import Image, ImageDraw, ImageFont
import cursorlab as L

S, CELL = L.S, L.CELL

def comet(pal):
    """pal = dict(edge, head, core, tail, tip, outer)"""
    im = L.new(); d = ImageDraw.Draw(im)
    hot = (3.4, 3.4)
    ux = uy = 1 / math.sqrt(2)
    # 尾（先画，头压上去）
    sx, sy = hot[0] + ux * 9.6, hot[1] + uy * 9.6
    for ang, ln, w in ((0, 16.0, 2.9), (23, 11.0, 2.2), (-23, 11.0, 2.2)):
        r = math.radians(45 + ang)
        L.taper(d, sx, sy, sx + math.cos(r) * ln, sy + math.sin(r) * ln, w, 0.5, pal["tail"])
    # 头
    L.blade(d, hot, 13.0, 2.7, a=0.70, b=0.40, edge=pal["edge"], ew=0.9, fill=pal["head"])
    # 内芯
    L.blade(d, (hot[0] + 1.6, hot[1] + 1.6), 7.2, 0.95, a=0.6, b=0.42,
            edge=None, fill=pal["core"])
    # 落点
    L.dot(d, hot[0] + 0.85, hot[1] + 0.85, 0.85, pal["tip"])
    return im

LIGHT = dict(edge=(4, 10, 20, 255), head=(240, 247, 255, 255), core=(255, 255, 255, 255),
             tail=(108, 189, 255, 235), tip=(255, 255, 255, 255))
DARKY = dict(edge=(232, 241, 252, 130), head=(17, 30, 52, 255), core=(122, 198, 255, 235),
             tail=(26, 84, 150, 235), tip=(96, 190, 255, 255))

def grow(im, f):
    one = im.resize((CELL, CELL), Image.LANCZOS)
    return one, one.resize((CELL * f, CELL * f), Image.LANCZOS)

def panel(w, h, kind):
    im = Image.new("RGB", (w, h)); px = im.load()
    for y in range(h):
        for x in range(w):
            if kind == "dark":
                px[x, y] = (8 + int(10 * x / w), 14 + int(12 * y / h), 26 + int(16 * x / w))
            elif kind == "light":
                v = 247 - int(9 * y / h)
                px[x, y] = (v, v + 2, v + 5)
            else:  # 深蓝玻璃窗
                px[x, y] = (18 + int(8 * x / w), 30 + int(10 * y / h), 52 + int(12 * x / w))
    return im

def main(out):
    F = 6
    cell = CELL * F
    Wt, Ht = 924, 818
    sh = panel(Wt, Ht, "dark")
    d = ImageDraw.Draw(sh)
    ft = ImageFont.truetype("/usr/share/fonts/opentype/noto/NotoSansCJK-Medium.ttc", 22)
    fb = ImageFont.truetype("/usr/share/fonts/opentype/noto/NotoSansCJK-Bold.ttc", 17)
    fs = ImageFont.truetype("/usr/share/fonts/opentype/noto/NotoSansCJK-Regular.ttc", 14)
    d.text((26, 16), "彗星 Comet · 双配色", font=ft, fill=(230, 240, 253))
    d.text((26, 46), "左：深底 6x　　中：浅底 6x　　右：实际大小 1x", font=fs, fill=(120, 148, 180))

    rows = [(LIGHT, "浅色版 Light", "给深色模式用：白核 + 蓝羽 + 深描边", "dark", "light"),
            (DARKY, "深色版 Dark", "给浅色模式用：墨核 + 蓝羽 + 浅描边", "light", "dark")]
    y = 78
    for pal, name, desc, main_bg, alt_bg in rows:
        im = comet(pal)
        one, up = grow(im, F)
        d.text((26, y + 60), name, font=fb, fill=(232, 242, 255))
        d.text((26, y + 88), desc, font=fs, fill=(138, 166, 200))
        x1 = 340
        t1 = panel(cell, cell, main_bg); t1.paste(up, (0, 0), up)
        sh.paste(t1, (x1, y)); d.rectangle([x1, y, x1 + cell - 1, y + cell - 1], outline=(38, 58, 88))

        x2 = x1 + cell + 18
        t2 = panel(cell, cell, alt_bg); t2.paste(up, (0, 0), up)
        sh.paste(t2, (x2, y)); d.rectangle([x2, y, x2 + cell - 1, y + cell - 1], outline=(38, 58, 88))
        if name.startswith("浅色"):
            d.line([x2 + 6, y + 6, x2 + cell - 7, y + cell - 7], fill=(132, 104, 104), width=2)
            d.line([x2 + cell - 7, y + 6, x2 + 6, y + cell - 7], fill=(132, 104, 104), width=2)
        x3 = x2 + cell + 18
        for k, bgk in enumerate((main_bg, alt_bg)):
            t3 = panel(CELL + 14, CELL + 14, bgk); t3.paste(one, (7, 7), one)
            sh.paste(t3, (x3 + k * (CELL + 22), y + cell // 2 - 22))
            d.rectangle([x3 + k * (CELL + 22), y + cell // 2 - 22,
                         x3 + k * (CELL + 22) + CELL + 13, y + cell // 2 - 9 + CELL],
                        outline=(38, 58, 88))
        y += cell + 44

    # 实景：深色桌面窗口
    y += 4
    d.text((26, y), "实景对照", font=fb, fill=(232, 242, 255))
    y += 30
    for pal, bgk, lab in ((LIGHT, "glass", "深色窗口上"), (DARKY, "light", "浅色窗口上")):
        im = comet(pal)
        one = im.resize((CELL, CELL), Image.LANCZOS)
        up = one.resize((CELL * 4, CELL * 4), Image.LANCZOS)
        w, h = 418, 190
        t = panel(w, h, bgk)
        # 画个窗口标题条
        td = ImageDraw.Draw(t)
        td.rectangle([0, 0, w, 34], fill=(30, 46, 74) if bgk == "glass" else (238, 240, 244))
        td.rectangle([0, 34, w, 35], fill=(56, 84, 124) if bgk == "glass" else (214, 218, 226))
        td.text((14, 9), "终端 · 用户空间", font=fs,
                fill=(206, 224, 246) if bgk == "glass" else (54, 62, 74))
        t.paste(up, (w // 2 - CELL * 2, 30), up)
        x = 26 if bgk == "glass" else 26 + 418 + 22
        ty = y if bgk == "glass" else y
        sh.paste(t, (x, ty if bgk == "glass" else ty))
        d = ImageDraw.Draw(sh)
        d.text((x + 10, ty + h - 24), lab, font=fs, fill=(150, 176, 208))
    y += 190 + 12
    d.text((26, Ht - 24), "(C) 2026 Quiddre (LZM). All Rights Reserved.", font=fs, fill=(96, 118, 148))
    sh.save(out); print(out, sh.size)

if __name__ == "__main__":
    main(sys.argv[1] if len(sys.argv) > 1 else "/tmp/comet.png")
