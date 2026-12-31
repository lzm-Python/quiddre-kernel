#!/usr/bin/env python3
"""生成一个"能真跑"的最小 PE32+ 样本，供 mono.qe 的加载器验证。

第四版（b153）：会读文件。样本按真 Windows 的写法调 KERNEL32.dll：

    CreateFileA("readme.txt") -> ReadFile -> WriteFile(把内容打到串口) -> CloseHandle

所有地址都用 RIP 相对（`lea` / `[rip+disp]`），只有 .data 里那个"前缀串指针"
靠 DIR64 重定位——这样"偏差不为零"那条路仍然是活的：加载器不重定位，
指针就指到旧首选地址上，读到的不是文案。

段布局：
  .text  0x1000  机器码
  .reloc 0x2000  一条 DIR64（.data 里的 p_prefix）
  .idata 0x3000  KERNEL32.dll 的 5 个导入
  .data  0x4000  读缓冲 256B、两个计数、p_prefix、前缀串、文件名
"""
import struct

IMAGE_BASE = 0x140000000
SECTION_ALIGN = 0x1000
FILE_ALIGN = 0x200

TEXT_RVA = 0x1000
RELOC_RVA = 0x2000
IDATA_RVA = 0x3000
DATA_RVA = 0x4000

DLL = b"KERNEL32.dll"
SYMS = [b"WriteFile", b"ExitProcess", b"CreateFileA", b"ReadFile", b"CloseHandle"]

BUF_OFF = 0x00      # 256 字节读缓冲
NVAR_OFF = 0x100    # ReadFile 的 lpNumberOfBytesRead
WVAR_OFF = 0x104    # WriteFile 的 lpNumberOfBytesWritten
PPFX_OFF = 0x108    # 指向前缀串的指针（要重定位）
PFX_OFF = 0x120     # 前缀串
NAME_OFF = 0x160    # "readme.txt"
PFX2_OFF = 0x1B0    # 第二段前缀串（lea 直接取，不吃重定位）
WNAME_OFF = 0x1D0   # "mono_out.txt"
WSRC_OFF = 0x1F0    # 要写进盘的内容

PREFIX = "PE 读到了 readme.txt：\n".encode("utf-8")
PREFIX2 = "PE 写盘并回读：\n".encode("utf-8")
FILENAME = b"readme.txt"
WNAME = b"mono_out.txt"
WSRC = b"MONO WROTE THIS LINE VIA QFS\n"
READ_MAX = 200


def build_idata():
    buf = bytearray()
    buf += b"\x00" * 40                     # 两个描述符（一项 + 全零收尾）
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

    def rva(o):
        return IDATA_RVA + o

    struct.pack_into("<IIIII", buf, 0, rva(ilt_off), 0, 0, rva(dll_off), rva(iat_off))
    for i, s in enumerate(SYMS):
        struct.pack_into("<Q", buf, ilt_off + i * 8, rva(name_off[s]))
        struct.pack_into("<Q", buf, iat_off + i * 8, rva(name_off[s]))
    slots = {s.decode(): rva(iat_off) + i * 8 for i, s in enumerate(SYMS)}
    return bytes(buf), slots


def build_data():
    buf = bytearray(0x240)
    struct.pack_into("<Q", buf, PPFX_OFF, IMAGE_BASE + DATA_RVA + PFX_OFF)
    buf[PFX_OFF:PFX_OFF + len(PREFIX)] = PREFIX
    buf[NAME_OFF:NAME_OFF + len(FILENAME) + 1] = FILENAME + b"\x00"
    buf[PFX2_OFF:PFX2_OFF + len(PREFIX2)] = PREFIX2
    buf[WNAME_OFF:WNAME_OFF + len(WNAME) + 1] = WNAME + b"\x00"
    buf[WSRC_OFF:WSRC_OFF + len(WSRC)] = WSRC
    return bytes(buf)


def build_text(slots, ret_n=True):
    code = bytearray()
    fix = []          # (disp32 所在位置, 目标 RVA)

    def lea(rx, target):
        code.extend(rx)                       # 48 8D 0D / 4C 8D 0D ...
        code.extend(b"\x00\x00\x00\x00")
        fix.append((len(code) - 4, target))

    def call(iat_rva):
        code.extend(b"\xFF\x15")
        code.extend(b"\x00\x00\x00\x00")
        fix.append((len(code) - 4, iat_rva))

    def mov_reg_rip(op, target):              # 48 8B 15 / 8B 05 / 44 8B 05
        code.extend(op)
        code.extend(b"\x00\x00\x00\x00")
        fix.append((len(code) - 4, target))

    # h = CreateFileA(name, 0, 0, 0)
    lea(b"\x48\x8D\x0D", DATA_RVA + NAME_OFF)
    code.extend(b"\x31\xD2")                  # xor edx, edx
    code.extend(b"\x45\x31\xC0")              # xor r8d, r8d
    code.extend(b"\x45\x31\xC9")              # xor r9d, r9d
    call(slots["CreateFileA"])
    code.extend(b"\x48\x89\xC3")              # mov rbx, rax  (h)

    # ReadFile(h, buf, 200, &n, 0)
    code.extend(b"\x48\x89\xD9")              # mov rcx, rbx
    lea(b"\x48\x8D\x15", DATA_RVA + BUF_OFF)
    code.extend(b"\x41\xB8" + struct.pack("<I", READ_MAX))
    lea(b"\x4C\x8D\x0D", DATA_RVA + NVAR_OFF)
    call(slots["ReadFile"])

    # WriteFile(1, prefix, len(prefix), &w)
    code.extend(b"\xB9\x01\x00\x00\x00")      # mov ecx, 1
    mov_reg_rip(b"\x48\x8B\x15", DATA_RVA + PPFX_OFF)   # mov rdx, [p_prefix]
    code.extend(b"\x41\xB8" + struct.pack("<I", len(PREFIX)))
    lea(b"\x4C\x8D\x0D", DATA_RVA + WVAR_OFF)
    call(slots["WriteFile"])

    # WriteFile(1, buf, n, &w)
    code.extend(b"\xB9\x01\x00\x00\x00")
    lea(b"\x48\x8D\x15", DATA_RVA + BUF_OFF)
    mov_reg_rip(b"\x44\x8B\x05", DATA_RVA + NVAR_OFF)   # mov r8d, [n]
    lea(b"\x4C\x8D\x0D", DATA_RVA + WVAR_OFF)
    call(slots["WriteFile"])

    # CloseHandle(h)
    code.extend(b"\x48\x89\xD9")              # mov rcx, rbx
    call(slots["CloseHandle"])

    # ---- 第二段：写盘再回读 ----
    # h1 = CreateFileA("mono_out.txt", GENERIC_WRITE, 0, 0)
    lea(b"\x48\x8D\x0D", DATA_RVA + WNAME_OFF)
    code.extend(b"\xBA\x00\x00\x00\x40")     # mov edx, 0x40000000
    code.extend(b"\x45\x31\xC0")              # xor r8d, r8d
    code.extend(b"\x45\x31\xC9")              # xor r9d, r9d
    call(slots["CreateFileA"])
    code.extend(b"\x48\x89\xC3")              # mov rbx, rax

    # WriteFile(h1, WSRC, len, &w)：写模式句柄，mono 先攒着
    code.extend(b"\x48\x89\xD9")              # mov rcx, rbx
    lea(b"\x48\x8D\x15", DATA_RVA + WSRC_OFF)
    code.extend(b"\x41\xB8" + struct.pack("<I", len(WSRC)))
    lea(b"\x4C\x8D\x0D", DATA_RVA + WVAR_OFF)
    call(slots["WriteFile"])

    # CloseHandle(h1)：关上才真落盘（走桌面的写代理）
    code.extend(b"\x48\x89\xD9")
    call(slots["CloseHandle"])

    # h2 = CreateFileA("mono_out.txt", 0, 0, 0)
    lea(b"\x48\x8D\x0D", DATA_RVA + WNAME_OFF)
    code.extend(b"\x31\xD2")
    code.extend(b"\x45\x31\xC0")
    code.extend(b"\x45\x31\xC9")
    call(slots["CreateFileA"])
    code.extend(b"\x48\x89\xC3")

    # ReadFile(h2, buf, 200, &n)
    code.extend(b"\x48\x89\xD9")
    lea(b"\x48\x8D\x15", DATA_RVA + BUF_OFF)
    code.extend(b"\x41\xB8" + struct.pack("<I", READ_MAX))
    lea(b"\x4C\x8D\x0D", DATA_RVA + NVAR_OFF)
    call(slots["ReadFile"])

    # WriteFile(1, prefix2, len(prefix2), &w)
    code.extend(b"\xB9\x01\x00\x00\x00")
    lea(b"\x48\x8D\x15", DATA_RVA + PFX2_OFF)
    code.extend(b"\x41\xB8" + struct.pack("<I", len(PREFIX2)))
    lea(b"\x4C\x8D\x0D", DATA_RVA + WVAR_OFF)
    call(slots["WriteFile"])

    # WriteFile(1, buf, n, &w)
    code.extend(b"\xB9\x01\x00\x00\x00")
    lea(b"\x48\x8D\x15", DATA_RVA + BUF_OFF)
    mov_reg_rip(b"\x44\x8B\x05", DATA_RVA + NVAR_OFF)
    lea(b"\x4C\x8D\x0D", DATA_RVA + WVAR_OFF)
    call(slots["WriteFile"])

    # CloseHandle(h2)
    code.extend(b"\x48\x89\xD9")
    call(slots["CloseHandle"])

    # return n（内置样本用 n 当返回值；demo.exe 回 0）
    if ret_n:
        mov_reg_rip(b"\x8B\x05", DATA_RVA + NVAR_OFF)
    else:
        code.extend(b"\x31\xC0")              # xor eax, eax
    code.extend(b"\xC3")

    for pos, target in fix:
        disp = target - (TEXT_RVA + pos + 4)
        struct.pack_into("<i", code, pos, disp)
    return bytes(code)


def pad_to(data, align):
    if len(data) % align:
        data = data + b"\x00" * (align - len(data) % align)
    return data


def build(ret_n=True):
    idata, slots = build_idata()
    text = build_text(slots, ret_n)
    data = build_data()
    text_raw = pad_to(text, FILE_ALIGN)
    idata_raw = pad_to(idata, FILE_ALIGN)
    data_raw = pad_to(data, FILE_ALIGN)

    reloc = struct.pack("<II", DATA_RVA, 8 + 2) + struct.pack("<H", (10 << 12) | PPFX_OFF)
    reloc = pad_to(reloc, FILE_ALIGN)

    size_image = SECTION_ALIGN * 5
    headers_size = FILE_ALIGN

    dos = bytearray(0x40)
    dos[0:2] = b"MZ"
    struct.pack_into("<I", dos, 0x3C, 0x40)

    coff = struct.pack("<HHIIIHH", 0x8664, 4, 0, 0, 0, 0xF0, 0x0022)

    opt = bytearray(0xF0)
    struct.pack_into("<H", opt, 0, 0x20B)
    opt[2] = 1
    struct.pack_into("<I", opt, 4, len(text_raw))
    struct.pack_into("<I", opt, 8, len(reloc) + len(idata_raw) + len(data_raw))
    struct.pack_into("<I", opt, 16, TEXT_RVA)
    struct.pack_into("<I", opt, 20, TEXT_RVA)
    struct.pack_into("<Q", opt, 24, IMAGE_BASE)
    struct.pack_into("<I", opt, 32, SECTION_ALIGN)
    struct.pack_into("<I", opt, 36, FILE_ALIGN)
    struct.pack_into("<HH", opt, 40, 6, 0)
    struct.pack_into("<HH", opt, 48, 6, 0)
    struct.pack_into("<I", opt, 56, size_image)
    struct.pack_into("<I", opt, 60, headers_size)
    struct.pack_into("<H", opt, 68, 3)
    struct.pack_into("<Q", opt, 72, 0x100000)
    struct.pack_into("<Q", opt, 80, 0x10000)
    struct.pack_into("<Q", opt, 88, 0x100000)
    struct.pack_into("<Q", opt, 96, 0x10000)
    struct.pack_into("<I", opt, 108, 16)
    struct.pack_into("<II", opt, 112 + 1 * 8, IDATA_RVA, 40)
    struct.pack_into("<II", opt, 112 + 5 * 8, RELOC_RVA, 8 + 2)

    rptr = FILE_ALIGN
    sections = bytearray()
    for name, vsize, va, raw, ch in (
        (b".text", len(text), TEXT_RVA, text_raw, 0x60000020),
        (b".reloc", 8 + 2, RELOC_RVA, reloc, 0x42000040),
        (b".idata", len(idata), IDATA_RVA, idata_raw, 0x40000040),
        (b".data", len(data), DATA_RVA, data_raw, 0xC0000040),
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
    return head + text_raw + reloc + idata_raw + data_raw


def emit_c(blob, path):
    lines = ["/* 由 tools/mkpe.py 生成，别手改。PE32+：调 KERNEL32.dll 的",
             " * CreateFileA/ReadFile/WriteFile/CloseHandle 读 readme.txt 打出来，",
             " * 再写一份 mono_out.txt 并回读；.data 里 p_prefix 有一条 DIR64 重定位。 */",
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

    if len(sys.argv) > 2 and sys.argv[1] == "--exe":
        # 盘上的第二个 PE：跟内置样本不是同一份（串不同、写盘名字不同、返回 0），
        # 这样"从盘上装"才看得出来装的是哪份。
        PREFIX = "DEMO.EXE 从盘上跑起来：\n".encode("utf-8")
        PREFIX2 = "DEMO.EXE 写盘并回读：\n".encode("utf-8")
        WNAME = b"demo_out.txt"
        WSRC = b"DEMO WROTE THIS FROM DISK\n"
        blob = build(ret_n=False)
        with open(sys.argv[2], "wb") as f:
            f.write(blob)
        print("wrote %s, %d bytes" % (sys.argv[2], len(blob)))
    else:
        out = sys.argv[1] if len(sys.argv) > 1 else "boot/usr/c/mono_sample.c"
        blob = build()
        emit_c(blob, out)
        print("wrote %s, %d bytes, 前缀 %d 字节" % (out, len(blob), len(PREFIX)))
