#!/bin/sh
# 造 MONO 的真 PE 样本：kernel32 空壳 DLL → 导入库 → hello.exe → C 字节数组
set -e
cd "$(dirname "$0")/../.."
OUT=tools/winpe/out
mkdir -p "$OUT"
CC=clang
TGT="--target=x86_64-pc-windows-msvc -ffreestanding -fno-stack-protector -fno-builtin -O1"
$CC $TGT -c -o "$OUT/k32.obj" tools/winpe/k32stub.c
lld-link /dll /noentry /nodefaultlib /out:"$OUT/kernel32.dll" /implib:"$OUT/libkernel32.a" \
    /export:GetStdHandle /export:WriteFile /export:ExitProcess /export:GetProcessHeap \
    /export:HeapAlloc /export:GetModuleHandleA /export:GetModuleHandleW /export:GetCommandLineA \
    "$OUT/k32.obj"
$CC $TGT -c -o "$OUT/mykdll.obj" tools/winpe/mykdll.c
lld-link /dll /noentry /nodefaultlib /base:0x180000000 /dynamicbase /pdb:none \
    /out:"$OUT/mykdll.dll" /implib:"$OUT/libmykdll.a" \
    "$OUT/mykdll.obj" "$OUT/libkernel32.a"

$CC $TGT -c -o "$OUT/hello.obj" tools/winpe/hello.c
lld-link /nodefaultlib /subsystem:console /entry:start /base:0x140000000 /dynamicbase \
    /out:"$OUT/hello.exe" /pdb:none "$OUT/hello.obj" "$OUT/libkernel32.a" "$OUT/libmykdll.a"
python3 - "$OUT/hello.exe" boot/usr/c/mono_win_pe.c <<'PY'
import sys
b = open(sys.argv[1], 'rb').read()
n = len(b)
with open(sys.argv[2], 'w') as f:
    f.write('/* 自动生成：tools/winpe/build.sh 把 hello.exe 摊成字节数组，勿手改 */\n')
    f.write('const int g_win_pe_len = %d;\n' % n)
    f.write('const unsigned char g_win_pe[] = {\n')
    for i in range(0, n, 16):
        f.write('    ' + ','.join('0x%02X' % c for c in b[i:i+16]) + ',\n')
    f.write('};\n')
print('hello.exe', n, '字节 ->', sys.argv[2])
PY

# ---- b169：user32/gdi32 空壳 + 真窗口样本 window.exe ----
$CC $TGT -c -o "$OUT/usr32.obj" tools/winpe/usrastub.c
lld-link /dll /noentry /nodefaultlib /out:"$OUT/user32.dll" /implib:"$OUT/libuser32.a" \
    /export:RegisterClassA /export:CreateWindowExA /export:ShowWindow /export:UpdateWindow \
    /export:GetMessageA /export:PeekMessageA /export:TranslateMessage /export:DispatchMessageA \
    /export:DefWindowProcA /export:PostQuitMessage /export:DestroyWindow /export:InvalidateRect \
    /export:GetClientRect /export:GetDC /export:ReleaseDC /export:BeginPaint /export:EndPaint \
    /export:SetTextColor /export:SetBkMode /export:TextOutA /export:CreateSolidBrush \
    /export:DeleteObject /export:FillRect "$OUT/usr32.obj"

$CC $TGT -c -o "$OUT/window.obj" tools/winpe/window.c
lld-link /nodefaultlib /subsystem:windows /entry:start /base:0x140000000 /dynamicbase \
    /out:"$OUT/window.exe" /pdb:none "$OUT/window.obj" "$OUT/libuser32.a" "$OUT/libkernel32.a"
python3 - "$OUT/window.exe" boot/usr/c/mono_win2_pe.c <<'PY2'
import sys
b = open(sys.argv[1], 'rb').read()
with open(sys.argv[2], 'w') as f:
    f.write('/* 自动生成：tools/winpe/build.sh 把 window.exe 摊成字节数组，勿手改 */\n')
    f.write('const int g_win2_pe_len = %d;\n' % len(b))
    f.write('const unsigned char g_win2_pe[] = {\n')
    for i in range(0, len(b), 16):
        f.write('    ' + ','.join('0x%02X' % c for c in b[i:i+16]) + ',\n')
    f.write('};\n')
print('window.exe', len(b), '字节 ->', sys.argv[2])
PY2
