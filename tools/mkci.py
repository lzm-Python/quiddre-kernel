# -*- coding: utf-8 -*-
"""生成 QK 双字词索引：jieba dict.txt 词频 + pypinyin 词组读音"""
import os, re
import jieba
from pypinyin import pinyin, Style

TOP = 12000
MINF = 30

src = os.path.join(os.path.dirname(jieba.__file__), 'dict.txt')
words = []
with open(src, encoding='utf-8') as f:
    for line in f:
        p = line.split()
        if len(p) < 2:
            continue
        w, fr = p[0], p[1]
        if len(w) != 2:
            continue
        if not re.fullmatch(r'[\u4e00-\u9fff]{2}', w):
            continue
        try:
            fr = int(fr)
        except ValueError:
            continue
        if fr < MINF:
            continue
        words.append((fr, w))
words.sort(reverse=True)
words = words[:TOP]
print("候选词", len(words))

# 复用单字表里的音节池
pool = {}
syl = []
def sid(s):
    if s not in pool:
        pool[s] = len(syl)
        syl.append(s)
    return pool[s]

# 单字表的音节
import importlib.util
pystr = open('/home/user/quiddre-kernel/boot/usr/c/pinyin.h', encoding='utf-8').read()
m = re.search(r'py_pool\[PY_SYL\]\[8\] = \{(.*?)\};', pystr, re.S)
for s in re.findall(r'"([a-z]+)"', m.group(1)):
    sid(s)

ent = []
for fr, w in words:
    py = pinyin(w, style=Style.NORMAL, heteronym=False)
    a = py[0][0]; b = py[1][0]
    if not re.fullmatch(r'[a-z]+', a) or not re.fullmatch(r'[a-z]+', b):
        continue
    # 两个音节拼起来长度要能落到拼音缓冲里（<=20）
    if len(a) + len(b) > 20:
        continue
    ent.append((ord(w[0]), ord(w[1]), sid(a), sid(b)))

out = ["/* 自动生成：tools/mkci.py（jieba 词频 + pypinyin）。勿手改。*/",
       "#ifndef QK_CI_H", "#define QK_CI_H",
       "#define CI_N %d" % len(ent),
       "static const struct { unsigned short c1, c2; unsigned short s1, s2; } ci_ent[CI_N] = {"]
line = ""
for c1, c2, s1, s2 in ent:
    item = "{%d,%d,%d,%d}," % (c1, c2, s1, s2)
    if len(line) + len(item) > 100:
        out.append("   " + line); line = ""
    line += item
out.append("   " + line); out.append("};"); out.append("#endif")
open('/home/user/quiddre-kernel/boot/usr/c/ci.h', 'w').write("\n".join(out) + "\n")
print("音节池", len(syl), "词条", len(ent))
