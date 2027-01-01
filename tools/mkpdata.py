#!/usr/bin/env python3
"""给链接好的 PE 挂异常表（.pdata + .xdata）。

gcc 在 Linux 上产的是 .eh_frame，ld -m i386pep 不会替你翻译成 Windows 的
.pdata/UNWIND_INFO。所以跟 mktls.py 一个路数：链完再手工挂。

样本用"独占一个段"的办法把函数起止交出来——顶层 asm 标签会被 gcc 排到 .text
开头，靠符号标末尾不可靠；独占段的话，段起止就是函数起止。

段名约定见下面的 FNS；没列进去的段不管。展开码一律按 CodeOffset 降序，
每一行 (偏移, 动作, 信息)，动作号照 Win64 的 UWOP_*：
    0 PUSH_NONVOL   1 ALLOC_LARGE   2 ALLOC_SMALL   3 SET_FPREG
    4 SAVE_NONVOL   5 SAVE_NONVOL_FAR   8 SAVE_XMM128   9 SAVE_XMM128_FAR
   10 PUSH_MACHFRAME

"chain": True 的函数会写成两段 UNWIND_INFO：链头（无码、带 CHAININFO、尾部挂
一个指向第二段的 RUNTIME_FUNCTION）+ 第二段（真码）。

表的项按 BeginAddress 升序写，UNWIND_INFO 依次贴在 pdata 后面。
"""
import struct
import sys

PDATA_ITEM = 12          # Begin / End / UnwindInfo，三个 u32 RVA

# qk_framed（real8）：push rbp / mov rsp,rbp / sub 0x40 / push rbx,rsi,rdi
QK_FRAMED = [(10, 0, 7), (9, 0, 6), (8, 0, 3), (7, 2, 7), (3, 3, 0), (1, 0, 5)]

# real9 的三层，序言都是 push rbp / mov rsp,rbp / sub N / push 一个寄存器：
#   层1（最外）：sub 0x10、push rdi
#   层2：sub 0x30、push rsi（链式续段）
#   层3（最内）：sub 0x20、movups xmm6,0x10(rsp)、push rbx
QK_L1 = [(9, 0, 7), (8, 2, 1), (4, 3, 0), (1, 0, 5)]
QK_L2 = [(9, 0, 6), (8, 2, 5), (4, 3, 0), (1, 0, 5)]
QK_L3 = [(29, 8, 6, 1), (9, 2, 3), (5, 0, 3), (4, 3, 0), (1, 0, 5)]

FNS = {
    ".qkfn":  {"kind": "handler"},
    ".qkfn2": {"codes": QK_FRAMED, "prolog": 10, "frame_reg": 5},
    ".qkfn3": {"codes": QK_L1, "prolog": 9, "frame_reg": 5},
    ".qkfn4": {"codes": QK_L2, "prolog": 9, "frame_reg": 5, "chain": True},
    ".qkfn5": {"codes": QK_L3, "prolog": 9, "frame_reg": 5},
    ".qkfn6": {"codes": [(0, 10, 1)], "prolog": 0, "frame_reg": 0},
}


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


def code_slots(c):
    """一条码占几个 USHORT：CountOfCodes 数的是槽，不是条。"""
    op, info = c[1], c[2]
    if op == 1:
        return 3 if info else 2
    if op in (4, 8):
        return 2
    if op in (5, 9):
        return 3
    return 1


def unwind_with_codes(codes, prolog, frame_reg, extra_flags=0):
    slots = sum(code_slots(c) for c in codes)
    info = bytes([0x01 | (extra_flags << 3), prolog, slots & 0xFF, frame_reg & 0xF])
    body = b""
    for c in codes:
        body += struct.pack("<H", (c[0] & 0xFF) | (c[1] << 8) | (c[2] << 12))
        if len(c) > 3:                 # 有的码后面还跟槽（偏移、大小）
            body += struct.pack("<H", c[3] & 0xFFFF)
    return info + body


def align4(blob):
    return blob + b"\0" * ((4 - len(blob) % 4) % 4)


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
    entries = []          # (begin, end, [blob...], 说明)：pdata 指向 blob[0]

    for sec_name, spec in FNS.items():
        sec = sec_of(secs, sec_name)
        if not sec:
            continue
        bg = sec["va"]
        en = sec["va"] + ((sec["vs"] + 15) & ~15)
        if spec.get("kind") == "handler":
            if "qk_handler" not in syms:
                sys.exit("符号表里缺 qk_handler")
            s, val = syms["qk_handler"]
            entries.append((bg, en, [unwind_with_handler(rva_of_section(secs, s, val))],
                            sec_name + " 无展开码 + 处理器"))
        elif spec.get("chain"):
            codes = spec["codes"]
            # 链头：无码、带 CHAININFO(4)、尾部 4 对齐后挂一个 RUNTIME_FUNCTION，
            # 它的 Unwind 得等排完 RVA 才知道，先占位。
            head = unwind_with_codes([], 0, 0, extra_flags=4)
            head = align4(head) + b"\0\0\0\0" * 3
            body = unwind_with_codes(codes, spec["prolog"], spec["frame_reg"])
            entries.append((bg, en, [head, body], sec_name + " %d 条展开码（链式）" % len(codes)))
        else:
            codes = spec["codes"]
            entries.append((bg, en,
                            [unwind_with_codes(codes, spec["prolog"], spec["frame_reg"])],
                            sec_name + " %d 条展开码" % len(codes)))

    if not entries:
        sys.exit("一个约定段都没有，没东西可写")
    entries.sort(key=lambda e: e[0])

    # 挑一个装得下的段：样本一长，.rodata 常被字符串挤满，就退到 .reloc/.idata。
    need = PDATA_ITEM * len(entries) + sum(
        sum((len(x) + 3) & ~3 for x in blobs) for (_, _, blobs, _) in entries)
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
    placed = []           # [(entry, [rva...])]
    for ent in entries:
        rvas = []
        for blob in ent[2]:
            cur = (cur + 3) & ~3
            rvas.append(host["va"] + cur)
            cur += len(blob)
        placed.append(rvas)
    total = cur
    if total > host["rs"]:
        sys.exit("段只剩 %d 字节，塞不下 %d" % (host["rs"] - host["vs"], total))

    # 链头的 RUNTIME_FUNCTION 要指到第二段，这时候才知道它的 RVA
    bodies = []
    for ent, rvas in zip(entries, placed):
        blobs = list(ent[2])
        if len(blobs) == 2:
            head = bytearray(blobs[0])
            struct.pack_into("<III", head, len(head) - 12, ent[0], ent[1], rvas[1])
            blobs[0] = bytes(head)
        bodies.append((rvas[0], blobs))

    pdata = b"".join(struct.pack("<III", bg, en, head_rva)
                     for (bg, en, _, _), (head_rva, _) in zip(entries, bodies))
    body = bytearray(pdata)
    for blobs_i, rvas in zip(bodies, placed):
        for blob, rva in zip(blobs_i[1], rvas):
            want = rva - pd_rva
            while len(body) < want:
                body.append(0)
            body += blob

    fo = host["rp"] + (pd_rva - host["va"])
    b[fo:fo + len(body)] = body

    struct.pack_into("<I", b, host["o"] + 8, total)                    # vsize
    struct.pack_into("<II", b, opt + 112 + 3 * 8, pd_rva, PDATA_ITEM * len(entries))
    open(dst, "wb").write(b)
    print("异常表挂在 RVA 0x%x：%d 条（%s），文件 %d 字节"
          % (pd_rva, len(entries), "；".join(e[3] for e in entries), len(b)))


if __name__ == "__main__":
    main()
