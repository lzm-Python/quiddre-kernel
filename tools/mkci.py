# -*- coding: utf-8 -*-
"""生成 QK 词索引：jieba 词频 + pypinyin 词组读音，支持 2/3/4 字词"""
import os, re
import jieba
from pypinyin import pinyin, Style

TOP = {2: 14000, 3: 16000, 4: 6000}
MINF = {2: 25, 3: 1, 4: 1}

src = os.path.join(os.path.dirname(jieba.__file__), 'dict.txt')
buckets = {2: [], 3: [], 4: []}
with open(src, encoding='utf-8') as f:
    for line in f:
        p = line.split()
        if len(p) < 2:
            continue
        w, fr = p[0], p[1]
        n = len(w)
        if n not in TOP:
            continue
        if not re.fullmatch(r'[\u4e00-\u9fff]+', w):
            continue
        try:
            fr = int(fr)
        except ValueError:
            continue
        if fr < MINF[n]:
            continue
        buckets[n].append((fr, w))

words = []
for n in (2, 3, 4):
    buckets[n].sort(reverse=True)
    pick = buckets[n][:TOP[n]]
    print("字数", n, "取", len(pick))
    words += pick

pool, syl = {}, []
def sid(s):
    if s not in pool:
        pool[s] = len(syl); syl.append(s)
    return pool[s]

pystr = open('/home/user/quiddre-kernel/boot/usr/c/pinyin.h', encoding='utf-8').read()
m = re.search(r'py_pool\[PY_SYL\]\[8\] = \{(.*?)\};', pystr, re.S)
for s in re.findall(r'"([a-z]+)"', m.group(1)):
    sid(s)
base_syl = len(syl)

ent = []
for fr, w in words:
    py = pinyin(w, style=Style.NORMAL, heteronym=False)
    rs = [x[0] for x in py]
    if not all(re.fullmatch(r'[a-z]+', r) for r in rs):
        continue
    if any(len(r) > 7 for r in rs):
        continue
    total = sum(len(r) for r in rs)
    if total > 20:
        continue
    ent.append(([ord(c) for c in w], [sid(r) for r in rs], len(w), total))

out = ["/* 自动生成：tools/mkci.py（jieba 词频 + pypinyin）。勿手改。*/",
       "#ifndef QK_CI_H", "#define QK_CI_H",
       "#define CI_N %d" % len(ent),
       "#define CI_SYL %d" % len(syl),
       "static const char ci_pool[CI_SYL][8] = {"]
line = "   "
for s in syl:
    item = ' "%s",' % s
    if len(line) + len(item) > 96:
        out.append(line); line = "   "
    line += item
out.append(line); out.append("};")
out.append("static const struct { unsigned short cp[4]; unsigned short s[4]; unsigned char n, pyl; } ci_ent[CI_N] = {")
line = ""
for cps, ss, n, tot in ent:
    cps = cps + [0] * (4 - n)
    ss = ss + [0] * (4 - n)
    item = "{%d,%d,%d,%d,%d,%d,%d,%d,%d,%d}," % (cps[0], cps[1], cps[2], cps[3],
                                                ss[0], ss[1], ss[2], ss[3], n, tot)
    if len(line) + len(item) > 96:
        out.append("   " + line); line = ""
    line += item
out.append("   " + line); out.append("};"); out.append("#endif")
open('/home/user/quiddre-kernel/boot/usr/c/ci.h', 'w').write("\n".join(out) + "\n")
print("词条", len(ent), "音节池", len(syl), "新增音节", len(syl) - base_syl)
