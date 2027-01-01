#!/usr/bin/env python3
"""给链接好的 PE 挂一张最小异常表（.pdata + .xdata）。

gcc 在 Linux 上产的是 .eh_frame，ld -m i386pep 不会替你翻译成 Windows 的
.pdata/UNWIND_INFO。所以跟 mktls.py 一个路数：链完再手工挂。

做的事：
  1. 从 COFF 符号表里取 qk_probe / qk_probe_end / qk_handler 三个函数的 RVA；
  2. 在最后一个 .rodata 段的 vsize 之后（4 字节对齐处）写 12 字节 RUNTIME_FUNCTION
     和 8 字节 UNWIND_INFO；
  3. 改可选头数据目录第 3 项（Exception Table）；
  4. 把那个段的 vsize 撑到覆盖新内容。

不新增段——新增段要动段表、SizeOfImage、对齐，能不动就不动。
"""
import struct
import sys

PDATA_LEN = 12          # Begin / End / UnwindInfo，三个 u32 RVA
UNW_FLAG_EHANDLER = 0x1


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


def main():
    src, dst = sys.argv[1], sys.argv[2]
    b = bytearray(open(src, "rb").read())
    lf = struct.unpack_from("<I", b, 0x3C)[0]
    nsec = struct.unpack_from("<H", b, lf + 6)[0]
    optsz = struct.unpack_from("<H", b, lf + 20)[0]
    opt = lf + 24
    nrv = struct.unpack_from("<I", b, opt + 108)[0]
    assert nrv >= 4, "数据目录项只有 %d 个，塞不进异常表" % nrv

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
    # qk_probe 独占一个段（.qkfn），段的起止就是它的起止——比"符号标记末尾"可靠。
    fn = [s for s in secs if s["name"].startswith(".qkfn")]
    if len(fn) != 1:
        sys.exit("段表里没有唯一的 .qkfn（找到 %d 个）" % len(fn))
    begin = fn[0]["va"]
    end = fn[0]["va"] + ((fn[0]["vs"] + 15) & ~15)
    if "qk_handler" not in syms:
        sys.exit("符号表里缺 qk_handler")
    frva = {
        "qk_probe": begin,
        "qk_probe_end": end,
        "qk_handler": rva_of_section(secs, syms["qk_handler"][0], syms["qk_handler"][1]),
    }

    # 挑一个能塞进尾部的段：优先最后一个 .rodata
    host = None
    for s in secs:
        if s["name"].startswith(".rodata") and s["rs"]:
            host = s
    if host is None:
        sys.exit("找不到能塞 .pdata 的 .rodata 段")

    base = host["va"] + ((host["vs"] + 3) & ~3)
    pd_rva = base
    xd_rva = base + PDATA_LEN
    total = (xd_rva + 8) - host["va"]
    if total > host["rs"]:
        sys.exit("段 .rodata 只剩 %d 字节，塞不下 %d" % (host["rs"] - host["vs"], total))

    # UNWIND_INFO：Version=1 / Flags=EHANDLER / 无展开码 / 无帧寄存器 / 后有 handler RVA
    # Version=1、Flags=EHANDLER(1)<<3、无展开码、无帧寄存器，尾随 handler RVA。
    unwind = bytes([0x09, 0x00, 0x00, 0x00]) + struct.pack("<I", frva["qk_handler"])
    # RUNTIME_FUNCTION
    rf = struct.pack("<III", frva["qk_probe"], frva["qk_probe_end"], xd_rva)

    fo = host["rp"] + (pd_rva - host["va"])
    b[fo:fo + PDATA_LEN] = rf
    b[fo + PDATA_LEN:fo + PDATA_LEN + 8] = unwind

    struct.pack_into("<I", b, host["o"] + 8, total)          # vsize
    struct.pack_into("<II", b, opt + 112 + 3 * 8, pd_rva, PDATA_LEN)   # dir3
    open(dst, "wb").write(b)
    print("异常表挂在 RVA 0x%x：%d 条，函数 0x%x..0x%x，展开信息 0x%x，处理器 0x%x（%d 字节）"
          % (pd_rva, 1, frva["qk_probe"], frva["qk_probe_end"], xd_rva,
             frva["qk_handler"], len(b)))


if __name__ == "__main__":
    main()
