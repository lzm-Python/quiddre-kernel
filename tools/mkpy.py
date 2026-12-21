# -*- coding: utf-8 -*-
"""从 pypinyin 生成 QK 桌面壳的拼音索引表（只收 GB2312 6763 字）"""
import sys
from pypinyin import pinyin, Style

FREQ = ("的一是了我不人在他有这个上们来到时大地为子中你说生国年着就那和要她出也得里后自以会家可下而过天去能对小多然于心学么之都好看起发当没成只如事把还用第样道想作种开美总从无情己面最女但现前些所同日手又行意动方期它头经长儿回位分爱老因很给名法间斯知世什两次使身者被高已亲其进此话常与活正感"
        "做件工东西南北水火山石田土人大小多少上下左右前后早晚年月日时分秒今明昨星期春夏秋冬风雨雪云天地花草树木鸟鱼虫马车门窗桌椅碗筷米面油盐菜肉饭汤茶酒糖果衣服鞋帽头手口眼耳鼻牙舌心肝血骨病医药院学校老师学生书笔纸字词句读说听写看走跑跳坐站睡醒买卖钱"
        "电脑网络文件系统内核进程线程内存磁盘键盘鼠标屏幕窗口按钮菜单图标设置退出开始运行关闭打开保存删除复制粘贴剪切撤销重做搜索查找替换打印输入输出编辑查看帮助关于版本升级下载安装卸载")

def normal(s):
    return pinyin(s, style=Style.NORMAL, heteronym=True)[0][:2]

chars = []
for cp in range(0x4E00, 0xA000):
    ch = chr(cp)
    try:
        ch.encode('gb2312')
    except UnicodeEncodeError:
        continue
    chars.append(cp)
print("gb2312 汉字:", len(chars))

def prio(cp):
    i = FREQ.find(chr(cp))
    return i if i >= 0 else 100000 + cp

pool = {}
ent = []   # (pyid, cp)
for cp in chars:
    rs = normal(chr(cp))
    for r in rs:
        r = ''.join(c for c in r if 'a' <= c <= 'z')
        if not r or len(r) > 7:
            continue
        if r not in pool:
            pool[r] = len(pool)
        ent.append((pool[r], cp))

syl = sorted(pool, key=lambda s: pool[s])
idx = {s: i for i, s in enumerate(syl)}
# 每条 (py, cp)，排序：拼音 -> 频度
ent = sorted(set(ent), key=lambda t: (t[0], prio(t[1])))

first = [0] * (len(syl) + 1)
cnt = 0
for i, s in enumerate(syl):
    first[i] = cnt
    cnt += sum(1 for e in ent if e[0] == i)
first[len(syl)] = cnt

out = ["/* 自动生成：tools/mkpy.py（pypinyin）。勿手改。*/",
       "#ifndef QK_PINYIN_H", "#define QK_PINYIN_H",
       "#define PY_SYL %d" % len(syl),
       "#define PY_ENT %d" % cnt,
       "static const char py_pool[PY_SYL][8] = {"]
line = "   "
for s in syl:
    item = ' "%s",' % s
    if len(line) + len(item) > 96:
        out.append(line); line = "   "
    line += item
out.append(line); out.append("};")
out.append("static const unsigned short py_first[PY_SYL + 1] = {")
line = "   "
for v in first:
    item = " %d," % v
    if len(line) + len(item) > 96:
        out.append(line); line = "   "
    line += item
out.append(line); out.append("};")
out.append("static const struct { unsigned short cp; unsigned short py; } py_ent[PY_ENT] = {")
line = ""
for pid, cp in ent:
    item = "{%d,%d}," % (cp, pid)
    if len(line) + len(item) > 100:
        out.append("   " + line); line = ""
    line += item
out.append("   " + line); out.append("};")
out.append("#endif")
open("/home/user/quiddre-kernel/boot/usr/c/pinyin.h", "w").write("\n".join(out) + "\n")
print("音节", len(syl), "条目", cnt)
