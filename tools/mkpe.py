#!/usr/bin/env python3
"""生成一个"能真跑"的最小 PE32+ 样本，供 mono.qe 的加载器验证。

第三版（b151）：带导入表。样本不再自己 `int 0x80`，而是调 `KERNEL32.dll` 的
`WriteFile`——和真 Windows 程序一样，走 IAT 间接调用：

    call qword ptr [rip + disp]      ; disp 指向 IAT 里的 WriteFile 槽

加载器读数据目录第 1 项（Import Directory），把 IAT 槽填成 QK 自己的桩函数地址。
IAT 槽里一开始写的是"名字 RVA"（和真 exe 一样），加载器不填就跳到这一带数据上，
立刻能看出来。

string/代码布局：
  .text  RVA 0x1000  机器码 + 消息串（消息地址有一条 DIR64 重定位）
  .reloc RVA 0x2000  一条 DIR64
  .idata RVA 0x3000  导入描述符、ILT、IAT、hint/name

image_base 仍是 0x140000000——要先 map_at 按地址落位，落不上才退回 mmap 加重定位。
"""
import struct

IMAGE_BASE = 0x140000000
SECTION_ALIGN = 0x1000
FILE_ALIGN = 0x200

TEXT_RVA = 0x1000
RELOC_RVA = 0x2000
IDATA_RVA = 0x3000

DLL = b"KERNEL32.dll"
SYMS = [b"WriteFile", b"ExitProcess"]

MSG = "导入表通了：WriteFile 从 KERNEL32.dll 解析进来，IAT 直接调用\n".encode("utf-8")
MSG_RVA = TEXT_RVA + 0x40


def build_idata():
    """返回 (.idata 内容, IAT 首槽 RVA, WriteFile 槽 RVA)"""
    # 描述符 20*2（一项 KERNEL32 + 一项全零收尾）
    buf = bytearray()
    desc_off = 0
    buf += b"\x00" * 40
    dll_off = len(buf)
    buf += DLL + b"\x00"
    while len(buf) % 8:
        buf += b"\x00"
    ilt_off = len(buf)
    buf += b"\x00" * (8 * (len(SYMS) + 1))
    iat_off = len(buf)
    buf += b"\x00" * (8 * (len(SYMS) + 1))
    name_off = {}
    for s in SYMS:
        name_off[s] = len(buf)
        buf += struct.pack("<H", 0) + s + b"\x00"
    while len(buf) % 8:
        buf += b"\x00"

    def rva(off):
        return IDATA_RVA + off

    struct.pack_into("<IIIII", buf, desc_off,
                     rva(ilt_off), 0, 0, rva(dll_off), rva(iat_off))
    for i, s in enumerate(SYMS):
        struct.pack_into("<Q", buf, ilt_off + i * 8, rva(name_off[s]))
        struct.pack_into("<Q", buf, iat_off + i * 8, rva(name_off[s]))
    return bytes(buf), rva(iat_off)


def build_text(iat_rva):
    code = bytearray()
    code += b"\xB9\x01\x00\x00\x00"                 # mov ecx, 1        (hFile，伪句柄)
    imm_at = len(code)                               # 这条 imm64 要重定位
    code += b"\x48\xBA" + struct.pack("<Q", IMAGE_BASE + MSG_RVA)  # mov rdx, msg
    code += b"\x41\xB8" + struct.pack("<I", len(MSG))  # mov r8d, len
    disp_at = len(code) + 2
    code += b"\xFF\x15\x00\x00\x00\x00"              # call [rip+disp]  -> IAT WriteFile
    code += b"\xC3"                                  # ret，把 WriteFile 的 rax 交给调用方
    code += b"\x90" * (0x40 - len(code))
    code += MSG
    # call 的 disp32 以"下一条指令"为基准
    disp = iat_rva - (TEXT_RVA + disp_at + 4)
    struct.pack_into("<i", code, disp_at, disp)
    return bytes(code), TEXT_RVA + imm_at + 2       # imm64 紧跟 48 BA 两字节前缀


def build_reloc(reloc_rva):
    ent = (10 << 12) | (reloc_rva - TEXT_RVA)        # IMAGE_REL_BASED_DIR64
    block = struct.pack("<II", TEXT_RVA, 8 + 2) + struct.pack("<H", ent)
    block += b"\x00" * (FILE_ALIGN - len(block))
    return block


def pad_to(data, align):
    if len(data) % align:
        data = data + b"\x00" * (align - len(data) % align)
    return data


def build():
    idata, iat_rva = build_idata()
    text, reloc_at = build_text(iat_rva)
    text_raw = pad_to(text, FILE_ALIGN)
    reloc = build_reloc(reloc_at)
    idata_raw = pad_to(idata, FILE_ALIGN)

    size_image = SECTION_ALIGN * 4
    headers_size = FILE_ALIGN

    dos = bytearray(0x40)
    dos[0:2] = b"MZ"
    struct.pack_into("<I", dos, 0x3C, 0x40)

    coff = struct.pack(
        "<HHIIIHH",
        0x8664,   # machine
        3,        # sections
        0,        # timestamp
        0, 0,     # symbols
        0xF0,     # SizeOfOptionalHeader
        0x0022,   # EXECUTABLE_IMAGE | LARGE_ADDRESS_AWARE
    )

    opt = bytearray(0xF0)
    struct.pack_into("<H", opt, 0, 0x20B)
    opt[2] = 1
    struct.pack_into("<I", opt, 4, len(text_raw))     # SizeOfCode
    struct.pack_into("<I", opt, 8, len(reloc) + len(idata_raw))
    struct.pack_into("<I", opt, 16, TEXT_RVA)         # AddressOfEntryPoint
    struct.pack_into("<I", opt, 20, TEXT_RVA)         # BaseOfCode
    struct.pack_into("<Q", opt, 24, IMAGE_BASE)
    struct.pack_into("<I", opt, 32, SECTION_ALIGN)
    struct.pack_into("<I", opt, 36, FILE_ALIGN)
    struct.pack_into("<HH", opt, 40, 6, 0)
    struct.pack_into("<HH", opt, 48, 6, 0)
    struct.pack_into("<I", opt, 56, size_image)
    struct.pack_into("<I", opt, 60, headers_size)
    struct.pack_into("<H", opt, 68, 3)                # CONSOLE
    struct.pack_into("<Q", opt, 72, 0x100000)
    struct.pack_into("<Q", opt, 80, 0x10000)
    struct.pack_into("<Q", opt, 88, 0x100000)
    struct.pack_into("<Q", opt, 96, 0x10000)
    struct.pack_into("<I", opt, 108, 16)              # NumberOfRvaAndSizes
    struct.pack_into("<II", opt, 112 + 1 * 8, IDATA_RVA, 40)   # 导入目录
    struct.pack_into("<II", opt, 112 + 5 * 8, RELOC_RVA, 8 + 2)  # 重定位目录

    rptr = FILE_ALIGN
    sections = bytearray()
    for name, vsize, va, raw, ch in (
        (b".text", len(text), TEXT_RVA, text_raw, 0x60000020),
        (b".reloc", 8 + 2, RELOC_RVA, reloc, 0x42000040),
        (b".idata", len(idata), IDATA_RVA, idata_raw, 0x40000040),
    ):
        hdr = bytearray(40)
        hdr[0:len(name)] = name
        struct.pack_into("<I", hdr, 8, vsize)
        struct.pack_into("<I", hdr, 12, va)
        struct.pack_into("<I", hdr, 16, len(raw))
        struct.pack_into("<I", hdr, 20, rptr)
        struct.pack_into("<I", hdr, 36, ch)
        sections += hdr
        rptr += len(raw)

    head = bytes(dos) + b"PE\x00\x00" + coff + bytes(opt) + bytes(sections)
    head += b"\x00" * (FILE_ALIGN - len(head))
    return head + text_raw + reloc + idata_raw


def emit_c(blob, path):
    lines = []
    lines.append("/* 由 tools/mkpe.py 生成，别手改。一个能真跑的 PE32+：.text 调 IAT 里的")
    lines.append(" * WriteFile，.idata 带 KERNEL32.dll 的导入表，.reloc 一条 DIR64。 */")
    lines.append("const unsigned char g_pe_sample[] = {")
    for i in range(0, len(blob), 12):
        chunk = blob[i:i + 12]
        lines.append("  " + ",".join("0x%02x" % b for b in chunk) + ",")
    lines.append("};")
    lines.append("const int g_pe_sample_len = %d;" % len(blob))
    lines.append("")
    with open(path, "w", encoding="utf-8") as f:
        f.write("\n".join(lines))


if __name__ == "__main__":
    import sys
    out = sys.argv[1] if len(sys.argv) > 1 else "boot/usr/c/mono_sample.c"
    blob = build()
    emit_c(blob, out)
    print("wrote %s, %d bytes, msg %d 字节" % (out, len(blob), len(MSG)))
