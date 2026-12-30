#!/usr/bin/env python3
"""生成一个"能真跑"的最小 PE32+ 样本，供 mono.qe 的加载器验证。

和上一版（只有头、没有代码）的区别：这一版带 .text 里的真机器码和一条 DIR64
重定位。机器码走的是 QK 的 int 0x80（rax=nr, rdi/rsi/rdx 三参），因为它要被
QK 直接跳进去执行，不是被 Windows 加载。

image_base 挑 0x140000000——真 Windows exe 的惯用首选基址，也是 QK 低区
匿名映射区（64 MiB）装不下的那一档。加载器要先用 map_at 按地址落位；
落不上才退回 mmap 并靠 .reloc 把 imm64 修一遍。
"""
import struct

IMAGE_BASE = 0x140000000
SECTION_ALIGN = 0x1000
FILE_ALIGN = 0x200

TEXT_RVA = 0x1000
RELOC_RVA = 0x2000

MSG = "PE 跑起来了：入口代码从镜像里直接执行，重定位已生效\n".encode("utf-8")
MSG_RVA = TEXT_RVA + 0x40


def build_text():
    code = bytearray()
    code += b"\xB8\x01\x00\x00\x00"              # mov eax, 1   (write)
    code += b"\xBF\x01\x00\x00\x00"              # mov edi, 1   (fd 1)
    imm_at = len(code)                            # 这条 imm64 要重定位
    code += b"\x48\xBE" + struct.pack("<Q", IMAGE_BASE + MSG_RVA)  # mov rsi, msg
    code += b"\xBA" + struct.pack("<I", len(MSG))  # mov edx, len
    code += b"\xCD\x80"                           # int 0x80
    # 直接把 write 的返回值当"入口返回值"交给调用方：76 就说明真写出去了
    code += b"\xC3"                               # ret
    # 补到字符串位置
    code += b"\x90" * (0x40 - len(code))
    code += MSG
    return bytes(code), TEXT_RVA + imm_at + 2  # imm64 紧跟 48 BE 两字节前缀


def build_reloc(reloc_rva):
    ent = (10 << 12) | (reloc_rva - TEXT_RVA)     # IMAGE_REL_BASED_DIR64
    block = struct.pack("<II", TEXT_RVA, 8 + 2) + struct.pack("<H", ent)
    block += b"\x00" * (FILE_ALIGN - len(block))  # 补零到文件对齐
    return block


def build():
    text, reloc_at = build_text()
    text_raw = text + b"\x00" * (FILE_ALIGN - len(text) % FILE_ALIGN if len(text) % FILE_ALIGN else 0)
    reloc = build_reloc(reloc_at)

    size_image = SECTION_ALIGN * 3
    headers_size = FILE_ALIGN

    dos = bytearray(0x40)
    dos[0:2] = b"MZ"
    struct.pack_into("<I", dos, 0x3C, 0x40)

    coff = struct.pack(
        "<HHIIIHH",
        0x8664,   # machine
        2,        # sections
        0,        # timestamp
        0, 0,     # symbols
        0xF0,     # SizeOfOptionalHeader
        0x0022,   # EXECUTABLE_IMAGE | LARGE_ADDRESS_AWARE
    )

    opt = bytearray(0xF0)
    struct.pack_into("<H", opt, 0, 0x20B)
    opt[2] = 1                                 # linker major
    struct.pack_into("<I", opt, 4, len(text_raw))     # SizeOfCode
    struct.pack_into("<I", opt, 8, len(reloc))        # SizeOfInitializedData
    struct.pack_into("<I", opt, 16, TEXT_RVA)         # AddressOfEntryPoint
    struct.pack_into("<I", opt, 20, TEXT_RVA)         # BaseOfCode
    struct.pack_into("<Q", opt, 24, IMAGE_BASE)
    struct.pack_into("<I", opt, 32, SECTION_ALIGN)
    struct.pack_into("<I", opt, 36, FILE_ALIGN)
    struct.pack_into("<HH", opt, 40, 6, 0)            # OS version
    struct.pack_into("<HH", opt, 48, 6, 0)            # subsystem version
    struct.pack_into("<I", opt, 56, size_image)
    struct.pack_into("<I", opt, 60, headers_size)
    struct.pack_into("<H", opt, 68, 3)                # CONSOLE
    struct.pack_into("<Q", opt, 72, 0x100000)         # stack reserve
    struct.pack_into("<Q", opt, 80, 0x10000)          # stack commit
    struct.pack_into("<Q", opt, 88, 0x100000)
    struct.pack_into("<Q", opt, 96, 0x10000)
    struct.pack_into("<I", opt, 108, 16)              # NumberOfRvaAndSizes

    dirs = [(RELOC_RVA, 8 + 2)]                       # 只有重定位目录（index 5）
    struct.pack_into("<II", opt, 112 + 5 * 8, RELOC_RVA, 8 + 2)

    sections = bytearray()
    for name, vsize, va, rsize, rptr, ch in (
        (b".text", len(text), TEXT_RVA, len(text_raw), FILE_ALIGN, 0x60000020),
        (b".reloc", 8 + 2, RELOC_RVA, len(reloc), FILE_ALIGN + len(text_raw), 0x42000040),
    ):
        hdr = bytearray(40)
        hdr[0:len(name)] = name
        struct.pack_into("<I", hdr, 8, vsize)
        struct.pack_into("<I", hdr, 12, va)
        struct.pack_into("<I", hdr, 16, rsize)
        struct.pack_into("<I", hdr, 20, rptr)
        struct.pack_into("<I", hdr, 36, ch)
        sections += hdr

    head = bytes(dos) + b"PE\x00\x00" + coff + bytes(opt) + bytes(sections)
    head += b"\x00" * (FILE_ALIGN - len(head))

    return head + text_raw + reloc


def emit_c(blob, path):
    lines = []
    lines.append("/* 由 tools/mkpe.py 生成，别手改。一个能真跑的 PE32+：.text 里是机器码，")
    lines.append(" * .reloc 里有一条 DIR64 指向 mov rsi 的 imm64。 */")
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
    print("wrote %s, %d bytes" % (out, len(blob)))
