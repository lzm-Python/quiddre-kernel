#!/usr/bin/env python3
"""给链接好的 PE 挂异常表（.pdata + .xdata）。

gcc 在 Linux 上产的是 .eh_frame，ld -m i386pep 不会替你翻译成 Windows 的
.pdata/UNWIND_INFO。所以跟 mktls.py 一个路数：链完再手工挂。

样本用"独占一个段"的办法把函数起止交出来——顶层 asm 标签会被 gcc 排到 .text
开头，靠符号标末尾不可靠；独占段的话，段起止就是函数起止。

段名约定（可以只有其一）：
    .qkfn   → qk_probe：无展开码、带 EHANDLER
    .qkfn2  → qk_framed：六条展开码、用 rbp 当帧指针

表的项按 BeginAddress 升序写，UNWIND_INFO 依次贴在 pdata 后面。
"""
import struct
import sys

PDATA_ITEM = 12          # Begin / End / UnwindInfo，三个 u32 RVA

# qk_framed 的序言（real8.c 里手写的汇编）：
#   1  push %rbp          → UWOP_PUSH_NONVOL rbp(5)
#   3  mov  %rsp, %rbp    → UWOP_SET_FPREG
#   7  sub  $0x40, %rsp   → UWOP_ALLOC_SMALL info=7（7*8+8 = 0x40）
#   8  push %rbx          → UWOP_PUSH_NONVOL rbx(3)
#   9  push %rsi          → UWOP_PUSH_NONVOL rsi(6)
#  10  push %rdi          → UWOP_PUSH_NONVOL rdi(7)
# 展开码按 CodeOffset 降序；共 6 个 slot（偶数，不用补 padding）。
QK_FRAMED_CODES = [
    (10, 0, 7),
    (9, 0, 6),
    (8, 0, 3),
    (7, 2, 7),
    (3, 3, 0),
    (1, 0, 5),
]
QK_FRAMED_PROLOG = 10
QK_FRAMED_FRAME_REG = 5          # rbp


def rva_of_section(secs, idx, val):
    return secs[idx - 1]["va"] + val


def read_symbols(b):
    lf = struct.unpack_from("<I", b, 0x3C)[0]
    # COFF 文件头从 lf+4 起：Machine/NSec/TimeDateStamp/PtrSym/NumSym/...
    ptr = struct.unpack_from("<I", b, lf + 12)[0]
    cnt = struct.unpack_from("<I", b, lf + 16)[0]
    if not ptr or not cnt:
        return {}
    strtab = ptr + cnt * 18
    out = {}
    i = 0
    while i < cnt:
        o = ptr + i * 18
        raw = b[o:o + 8]
        if raw[0:4] == b"\0\0\0\0":
            off = struct.unpack_from("<I", b, o + 4)[0]
            e = b.index(b"\0", strtab + off)
            name = b[strtab + off:e].decode(errors="replace")
        else:
            name = raw.rstrip(b"\0").decode(errors="replace")
        val = struct.unpack_from("<I", b, o + 8)[0]
        sec = struct.unpack_from("<h", b, o + 12)[0]
        naux = b[o + 17]
        if name and sec > 0:
            out.setdefault(name, (sec, val))
        i += 1 + naux
    return out


def sec_of(secs, name):
    # 段名在 PE 里限 8 字节，ld 会给名字补尾点（.rodata.）；比较前先削掉。
    hit = [s for s in secs if s["name"].rstrip(".") == name]
    return hit[0] if len(hit) == 1 else None


def unwind_with_handler(handler_rva):
    # Version=1、Flags=EHANDLER(1)<<3、无展开码、无帧寄存器，尾随 handler RVA
    return bytes([0x01 | (1 << 3), 0, 0, 0]) + struct.pack("<I", handler_rva)


def unwind_with_codes(codes, prolog, frame_reg):
    info = bytes([0x01, prolog, len(codes), frame_reg & 0xF])
    body = b"".join(struct.pack("<H", (off & 0xFF) | (op << 8) | (inf << 12))
                    for (off, op, inf) in codes)
    return info + body


def main():
    src, dst = sys.argv[1], sys.argv[2]
    b = bytearray(open(src, "rb").read())
    lf = struct.unpack_from("<I", b, 0x3C)[0]
    nsec = struct.unpack_from("<H", b, lf + 6)[0]
    optsz = struct.unpack_from("<H", b, lf + 20)[0]
    opt = lf + 24
    nrv = struct.unpack_from("<I", b, opt + 108)[0]
    if nrv < 4:
        sys.exit("数据目录项只有 %d 个，塞不进异常表" % nrv)

    secs = []
    for i in range(nsec):
        o = opt + optsz + i * 40
        secs.append({
            "o": o,
            "name": bytes(b[o:o + 8]).rstrip(b"\0").decode(errors="replace"),
            "vs": struct.unpack_from("<I", b, o + 8)[0],
            "va": struct.unpack_from("<I", b, o + 12)[0],
            "rs": struct.unpack_from("<I", b, o + 16)[0],
            "rp": struct.unpack_from("<I", b, o + 20)[0],
        })

    syms = read_symbols(b)
    entries = []          # (begin, end, unwind_bytes, 说明)

    s1 = sec_of(secs, ".qkfn")
    if s1:
        if "qk_handler" not in syms:
            sys.exit("符号表里缺 qk_handler")
        sec, val = syms["qk_handler"]
        h = rva_of_section(secs, sec, val)
        entries.append((s1["va"], s1["va"] + ((s1["vs"] + 15) & ~15),
                        unwind_with_handler(h), "qk_probe 无展开码 + 处理器"))

    s2 = sec_of(secs, ".qkfn2")
    if s2:
        entries.append((s2["va"], s2["va"] + ((s2["vs"] + 15) & ~15),
                        unwind_with_codes(QK_FRAMED_CODES, QK_FRAMED_PROLOG, QK_FRAMED_FRAME_REG),
                        "qk_framed %d 条展开码" % len(QK_FRAMED_CODES)))

    if not entries:
        sys.exit("既没有 .qkfn 也没有 .qkfn2，没东西可写")
    entries.sort(key=lambda e: e[0])

    # 挑一个装得下的段：样本一长，.rodata 常被字符串挤满，就退到 .reloc/.idata。
    need = PDATA_ITEM * len(entries) + sum((len(b) + 3) & ~3 for (_, _, b, _) in entries)
    host = None
    for want in (".rodata", ".reloc", ".idata"):
        cand = [s for s in secs if s["name"].rstrip(".").startswith(want) and s["rs"]]
        cand = [s for s in cand if s["rs"] - ((s["vs"] + 3) & ~3) >= need]
        if cand:
            host = max(cand, key=lambda s: s["rs"] - s["vs"])
            break
    if host is None:
        sys.exit("没有哪个段还剩 %d 字节给异常表" % need)

    # 布局：pdata 数组 + 各函数的 UNWIND_INFO（4 字节对齐）
    cur = (host["vs"] + 3) & ~3
    pd_rva = host["va"] + cur
    cur += PDATA_ITEM * len(entries)
    xd_rvas = []
    for (_, _, blob, _) in entries:
        cur = (cur + 3) & ~3
        xd_rvas.append(host["va"] + cur)
        cur += len(blob)
    total = cur
    if total > host["rs"]:
        sys.exit("段 .rodata 只剩 %d 字节，塞不下 %d" % (host["rs"] - host["vs"], total))

    pdata = b"".join(struct.pack("<III", bg, en, xd)
                     for (bg, en, _, _), xd in zip(entries, xd_rvas))
    body = bytearray(pdata)
    for (_, _, ub, _), xd in zip(entries, xd_rvas):
        want = xd - pd_rva
        while len(body) < want:
            body.append(0)
        body += ub

    fo = host["rp"] + (pd_rva - host["va"])
    b[fo:fo + len(body)] = body

    struct.pack_into("<I", b, host["o"] + 8, total)                    # vsize
    struct.pack_into("<II", b, opt + 112 + 3 * 8, pd_rva, PDATA_ITEM * len(entries))
    open(dst, "wb").write(b)
    print("异常表挂在 RVA 0x%x：%d 条（%s），文件 %d 字节"
          % (pd_rva, len(entries), "；".join(e[3] for e in entries), len(b)))


if __name__ == "__main__":
    main()
