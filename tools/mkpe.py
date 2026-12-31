#!/usr/bin/env python3
"""生成一个带导入表的最小 PE32+ 样本，给 mono.qe 的加载器验证"导入解析"。

这一版比上一版多了三样东西：
1. .idata 段：一条 kernel32.dll 的导入描述符，ILT/IAT 各两项（GetStdHandle、WriteFile）
2. 入口代码按 Windows x64 调用约定走：rcx/rdx/r8/r9 + 影子空间，
   真正"调 Win32 函数"——只不过这些函数的落地是 QK 自己的桩
3. 一条 DIR64 重定位，指的还是 mov rdx 的 imm64

入口不再自己 int 0x80，而是：
    h = GetStdHandle(-11)
    WriteFile(h, msg, len, &written, 0)
    返回 0
这样只要 IAT 没被填对，程序立刻崩；填对了才会看到那句话。

段落布局：.text 0x1000 / .idata 0x2000 / .reloc 0x3000
"""
import struct

IMAGE_BASE = 0x140000000
SECTION_ALIGN = 0x1000
FILE_ALIGN = 0x200

TEXT_RVA = 0x1000
IDATA_RVA = 0x2000
RELOC_RVA = 0x3000

MSG = "PE 里的 Win32 调用打通了：GetStdHandle + WriteFile 都从 IAT 来\n".encode("utf-8")
MSG_OFF = 0x60

# .idata 内部偏移
D_ILT = 0x28
D_IAT = 0x40
D_H1 = 0x58
D_H2 = 0x67
D_DLL = 0x73

IMP_GETSTDHANDLE = IDATA_RVA + D_IAT
IMP_WRITEFILE = IDATA_RVA + D_IAT + 8


def build_text():
    code = bytearray()
    code += b"\x48\x83\xEC\x48"                       # sub rsp, 0x48
    code += b"\xB9" + struct.pack("<i", -11)          # mov ecx, -11 (STD_OUTPUT_HANDLE)
    at_call1 = len(code) + 2
    code += b"\xFF\x15\x00\x00\x00\x00"               # call [rip+0] 稍后补
    code += b"\x48\x89\xC1"                           # mov rcx, rax
    at_imm = len(code) + 2
    code += b"\x48\xBA" + struct.pack("<Q", IMAGE_BASE + TEXT_RVA + MSG_OFF)  # mov rdx, msg
    code += b"\x41\xB8" + struct.pack("<I", len(MSG))  # mov r8d, len
    code += b"\x4C\x8D\x4C\x24\x28"                   # lea r9, [rsp+0x28]
    code += b"\x48\xC7\x44\x24\x20\x00\x00\x00\x00"   # mov qword [rsp+0x20], 0 (overlapped)
    code += b"\x48\xC7\x44\x24\x28\x00\x00\x00\x00"   # mov qword [rsp+0x28], 0 (written)
    at_call2 = len(code) + 2
    code += b"\xFF\x15\x00\x00\x00\x00"               # call [rip+0] 稍后补
    code += b"\x48\x83\xC4\x48"                       # add rsp, 0x48
    code += b"\x31\xC0"                               # xor eax, eax
    code += b"\xC3"                                   # ret

    # 补两条 call 的位移：目标 RVA - 下一条指令的 RVA（RIP 相对，不需要重定位）
    def patch(buf, at, target_rva):
        nxt_rva = TEXT_RVA + at + 4
        struct.pack_into("<i", buf, at, target_rva - nxt_rva)

    patch(code, at_call1, IMP_GETSTDHANDLE)
    patch(code, at_call2, IMP_WRITEFILE)

    assert len(code) <= MSG_OFF, "code overruns msg slot"
    code += b"\x90" * (MSG_OFF - len(code))
    code += MSG
    # 重定位块里的偏移是"页内偏移"，不是 RVA——早先这里多加了 TEXT_RVA，被当成 type 0xB
    return bytes(code), at_imm


def kv(s):
    return s.encode("ascii") + b"\x00"


def build_idata():
    b = bytearray()
    b += b"\x00" * D_ILT
    ilt = struct.pack("<QQQ", IDATA_RVA + D_H1, IDATA_RVA + D_H2, 0)
    b += ilt
    iat = ilt  # 初始内容抄一份，加载器会把它改成函数地址
    b += iat
    assert len(b) == D_H1
    h1 = struct.pack("<H", 0) + kv("GetStdHandle")
    b += h1
    assert len(b) == D_H2
    h2 = struct.pack("<H", 0) + kv("WriteFile")
    b += h2
    assert len(b) == D_DLL
    b += kv("kernel32.dll")

    d0 = struct.pack("<IIIII", IDATA_RVA + D_ILT, 0, 0, IDATA_RVA + D_DLL, IDATA_RVA + D_IAT)
    b[0:20] = d0
    # 第二个描述符保持全零，作为结束
    return bytes(b)


def build_reloc(reloc_off_in_text):
    ent = (10 << 12) | (reloc_off_in_text)     # IMAGE_REL_BASED_DIR64，页内偏移
    block = struct.pack("<II", TEXT_RVA, 8 + 2) + struct.pack("<H", ent)
    block += b"\x00" * (FILE_ALIGN - len(block))
    return block


def pad(data, align=FILE_ALIGN):
    if len(data) % align == 0:
        return data
    return data + b"\x00" * (align - len(data) % align)


def build():
    text, reloc_off = build_text()
    idata = build_idata()
    reloc = build_reloc(reloc_off)

    text_raw = pad(text)
    idata_raw = pad(idata)
    size_image = SECTION_ALIGN * 4

    dos = bytearray(0x40)
    dos[0:2] = b"MZ"
    struct.pack_into("<I", dos, 0x3C, 0x40)

    coff = struct.pack(
        "<HHIIIHH",
        0x8664, 3, 0, 0, 0,
        0xF0,       # SizeOfOptionalHeader
        0x0022,     # EXECUTABLE_IMAGE | LARGE_ADDRESS_AWARE
    )

    opt = bytearray(0xF0)
    struct.pack_into("<H", opt, 0, 0x20B)
    opt[2] = 1
    struct.pack_into("<I", opt, 4, len(text_raw))
    struct.pack_into("<I", opt, 8, len(idata_raw) + len(reloc))
    struct.pack_into("<I", opt, 16, TEXT_RVA)
    struct.pack_into("<I", opt, 20, TEXT_RVA)
    struct.pack_into("<Q", opt, 24, IMAGE_BASE)
    struct.pack_into("<I", opt, 32, SECTION_ALIGN)
    struct.pack_into("<I", opt, 36, FILE_ALIGN)
    struct.pack_into("<HH", opt, 40, 6, 0)
    struct.pack_into("<HH", opt, 48, 6, 0)
    struct.pack_into("<I", opt, 56, size_image)
    struct.pack_into("<I", opt, 60, FILE_ALIGN)
    struct.pack_into("<H", opt, 68, 3)          # CONSOLE
    struct.pack_into("<Q", opt, 72, 0x100000)
    struct.pack_into("<Q", opt, 80, 0x10000)
    struct.pack_into("<Q", opt, 88, 0x100000)
    struct.pack_into("<Q", opt, 96, 0x10000)
    struct.pack_into("<I", opt, 108, 16)
    # 目录 1 = 导入，目录 5 = 重定位
    struct.pack_into("<II", opt, 112 + 1 * 8, IDATA_RVA, 0x40)
    struct.pack_into("<II", opt, 112 + 5 * 8, RELOC_RVA, 8 + 2)

    sections = bytearray()
    for name, vsize, va, rsize, rptr, ch in (
        (b".text", len(text), TEXT_RVA, len(text_raw), FILE_ALIGN, 0x60000020),
        (b".idata", len(idata), IDATA_RVA, len(idata_raw), FILE_ALIGN + len(text_raw), 0xC0000040),
        (b".reloc", 8 + 2, RELOC_RVA, len(reloc), FILE_ALIGN + len(text_raw) + len(idata_raw), 0x42000040),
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
    return head + text_raw + idata_raw + reloc


def emit_c(blob, path):
    lines = ["/* 由 tools/mkpe.py 生成，别手改。",
             " * 带导入表的 PE32+：入口按 Win64 约定调 GetStdHandle 与 WriteFile，",
             " * 两者都从 .idata 的 IAT 取地址；还有一条 DIR64 指向 mov rdx 的 imm64。 */",
             "const unsigned char g_pe_sample[] = {"]
    for i in range(0, len(blob), 12):
        lines.append("  " + ",".join("0x%02x" % b for b in blob[i:i + 12]) + ",")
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
