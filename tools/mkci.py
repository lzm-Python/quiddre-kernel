# -*- coding: utf-8 -*-
"""生成 QK 词索引：jieba 词频 + pypinyin 词组读音，支持 2/3/4 字词"""
import os, re
import jieba
from pypinyin import pinyin, Style

TOP = {2: 14000, 3: 16000, 4: 6000}
MINF = {2: 25, 3: 1, 4: 1}

BOOST = {
    "你好", "您好", "谢谢", "再见", "对不起", "没关系", "不好意思", "麻烦",
    "请问", "帮忙", "早安", "晚安", "早上好", "晚上好", "中午好", "生日快乐",
    "新年快乐", "恭喜", "加油", "保重", "辛苦了", "收到", "明白", "知道",
    "不懂", "会不会", "是不是", "有没有", "能不能", "可不可以", "怎么办", "为什么",
    "怎么样", "好不好", "对不对", "咱们", "大家", "别人", "东西", "事情",
    "时候", "地方", "感觉", "心情", "开心", "高兴", "难过", "有空",
    "休息", "吃饭", "睡觉", "起床", "上班", "下班", "回家", "出去",
    "出门", "过来", "过去", "回来", "进去", "看看", "说说", "想想",
    "试试", "等等", "慢点", "快点", "小心", "注意", "平时", "最近",
    "以前", "刚才", "马上", "立刻", "终于", "已经", "还没", "一直",
    "常常", "偶尔", "可能", "也许", "大概", "差不多", "确定", "肯定",
    "应该", "必须", "需要", "想要", "打算", "准备", "开始", "结束",
    "完成", "继续", "停止", "出发", "抱歉", "感谢", "欢迎", "祝福",
    "恭喜发财", "一路平安", "早点休息", "干什么", "去哪儿", "多少钱", "有意思", "好玩",
    "好看", "好听", "好吃", "可爱", "漂亮", "舒服", "麻烦你", "谢谢你",
    "对不起啊", "没关系啊",
}
BOOST_W = 800     # 日常词放大：jieba 是新闻语料，口语词频被压得很低
BOOST1 = {"你好", "您好", "谢谢", "再见", "对不起", "没关系", "不好意思", "请问", "麻烦", "帮忙",
          "早安", "晚安", "生日快乐", "新年快乐", "恭喜", "加油", "辛苦了", "收到", "早上好", "晚上好"}
BOOST1_W = 6000   # 打招呼的词必须排在最前，新闻语料里它们几乎不出现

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
        if w in BOOST1:
            fr = max(fr, 1) * BOOST1_W
        elif w in BOOST:
            fr = max(fr, 1) * BOOST_W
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
