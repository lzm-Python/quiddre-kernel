#!/usr/bin/env python3
"""给一个已经链好的 PE32+ 补上 TLS 目录（数据目录第 9 项）。

gcc 在 Linux 上产不出 PE 的 TLS 模型，ld 也不会替我们摆 .tls 目录，所以这一步
在链接之后做手工：在第二个 .rodata 段的尾部空档里放 40 字节目录 + 16 字节 raw，
在 .bss 尾部加 8 字节给 AddressOfIndex 用，再把目录项挂进可选头。
程序自己按 PE 头去找（real6.c），不需要任何链接期符号。

用法：mktls.py in.exe out.exe
"""
import struct
import sys

DIR_LEN = 40
RAW = b"QKTLS\x00\x00\x00"          # 16 字节 raw data，被拷进 TLS 块
RAW = RAW + b"\x00" * (16 - len(RAW))
RAW_OFF = 0x90                       # 目录落在段内 0x68，raw 紧跟其后
DIR_OFF = 0x68


def main(src, dst):
    b = bytearray(open(src, "rb").read())
    lfanew = struct.unpack_from("<I", b, 0x3C)[0]
    nsec = struct.unpack_from("<H", b, lfanew + 6)[0]
    opt = lfanew + 24
    size_opt = struct.unpack_from("<H", b, lfanew + 20)[0]
    image_base = struct.unpack_from("<Q", b, opt + 24)[0]
    sectab = opt + size_opt

    secs = []
    for i in range(nsec):
        o = sectab + i * 40
        name = bytes(b[o:o + 8]).rstrip(b"\x00").decode("latin1")
        vsize, va, rawsize, rawoff = struct.unpack_from("<IIII", b, o + 8)
        secs.append({"i": i, "o": o, "name": name, "vsize": vsize, "va": va,
                     "rawsize": rawsize, "rawoff": rawoff})

    rod = [s for s in secs if s["name"].startswith(".rodata") or s["name"].startswith(".rdata")]
    bss = [s for s in secs if s["name"].startswith(".bss")]
    if len(rod) < 2 or not bss:
        raise SystemExit("这个 PE 的段形状不对：要两个 .rodata 和一个 .bss")
    rd = rod[1]
    bs = bss[0]

    need = DIR_OFF + DIR_LEN + len(RAW)
    if rd["vsize"] + need > rd["rawsize"]:
        raise SystemExit("第二个 .rodata 的尾部空档不够（要 %d 字节）" % need)

    dir_rva = rd["va"] + rd["vsize"]
    raw_rva = rd["va"] + rd["vsize"] + DIR_LEN
    idx_rva = bs["va"] + bs["vsize"]
    file_dir = rd["rawoff"] + rd["vsize"]
    file_raw = file_dir + DIR_LEN

    # 目录本体：Start / End / AddressOfIndex / Callbacks / SizeOfZeroFill / Characteristics
    struct.pack_into("<QQQQII", b, file_dir,
                     image_base + raw_rva, image_base + raw_rva + len(RAW),
                     image_base + idx_rva, 0, 8, 0)
    b[file_raw:file_raw + len(RAW)] = RAW

    # 段大小：.rodata 扩到覆盖目录 + raw；.bss 扩 8 字节给索引槽
    struct.pack_into("<I", b, rd["o"] + 8, rd["vsize"] + need)
    struct.pack_into("<I", b, bs["o"] + 8, bs["vsize"] + 8)

    # 可选头里第 9 项数据目录
    struct.pack_into("<II", b, opt + 112 + 9 * 8, dir_rva, DIR_LEN)

    open(dst, "wb").write(b)
    print("TLS 目录挂在 RVA 0x%x，raw 0x%x，索引槽 0x%x（%d 字节）"
          % (dir_rva, raw_rva, idx_rva, len(b)))


if __name__ == "__main__":
    if len(sys.argv) != 3:
        raise SystemExit("用法：mktls.py in.exe out.exe")
    main(sys.argv[1], sys.argv[2])
