#!/usr/bin/env python3
"""QK 冒烟小工具：开 QEMU、按键、截图、串口日志落盘。

用法：qrun.py --keys "l s ret" --shot /tmp/a.png --wait 8 --log /tmp/q.log
每个 key 之间默认隔 0.12s；"sleep-1.5" 表示停 1.5 秒。
"""
import argparse, os, shutil, socket, subprocess, sys, time

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
MON = "/tmp/qrun.mon"
DISK = "/tmp/qrun-disk.img"


def mon(cmd, wait=0.15):
    s = socket.socket(socket.AF_UNIX)
    s.settimeout(5)
    s.connect(MON)
    time.sleep(0.08)
    try:
        s.recv(65536)
    except Exception:
        pass
    s.sendall((cmd + "\n").encode())
    time.sleep(wait)
    try:
        s.recv(65536)
    except Exception:
        pass
    s.close()


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--keys", default="")
    ap.add_argument("--shot", default="/tmp/qrun.png")
    ap.add_argument("--wait", type=float, default=8.0)
    ap.add_argument("--log", default="/tmp/qrun.log")
    ap.add_argument("--iso", default=os.path.join(ROOT, "qk.iso"))
    ap.add_argument("--keep", action="store_true")
    ap.add_argument("--cpu", default="qemu64")
    ap.add_argument("--dclick", default="")   # "x,y"：移动过去双击两下
    ap.add_argument("--seq", default="")      # 动作序列，见下
    ap.add_argument("--diskimg", default="")   # 用现成的盘，别拿 build/qfs.img 覆盖
    ap.add_argument("--ahci", action="store_true")
    ap.add_argument("--dev", action="append", default=[])
    ap.add_argument("--nic", default="none")
    ap.add_argument("--netdev", default="")  # 追加 -device，可重复
    ap.add_argument("--vga", default="std")  # q35 + AHCI 硬盘，验证真盘驱动
    a = ap.parse_args()

    for p in (MON, a.log):
        if os.path.exists(p):
            os.unlink(p)
    disk = a.diskimg if a.diskimg else DISK
    if not a.diskimg:
        shutil.copyfile(os.path.join(ROOT, "build/qfs.img"), DISK)

    env = dict(os.environ)
    env["QEMU_MODULE_DIR"] = "/home/user/local/root/usr/lib/x86_64-linux-gnu/qemu"
    env["QEMU_DATADIR"] = "/home/user/local/root/usr/share/qemu"

    if a.ahci:
        qargs = ["-M", "q35", "-cdrom", a.iso,
                 "-drive", "file=%s,format=raw,if=none,id=d0,file.locking=off" % disk,
                 "-device", "ide-hd,drive=d0,bus=ide.0"]
        qargs += sum([["-device", d] for d in a.dev], [])
        if a.netdev:
            qargs += ["-netdev", a.netdev]
    else:
        qargs = ["-M", "pc", "-cdrom", a.iso,
                 "-drive", "file=%s,format=raw,if=ide,index=0,file.locking=off" % disk]
    p = subprocess.Popen(
        ["qemu-system-x86_64", "-L", "/home/user/local/root/usr/share/qemu", "-nic", a.nic] + qargs + ["-cpu", a.cpu, "-m", "256M",
         "-serial", "file:%s" % a.log, "-display", "none",
         "-monitor", "unix:%s,server,nowait" % MON, "-no-reboot",
         "-rtc", "base=utc,clock=host"],
        stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL, env=env)
    time.sleep(a.wait)

    for tok in a.keys.split():
        if tok.startswith("sleep-"):
            time.sleep(float(tok.split("-", 1)[1]))
        else:
            mon("sendkey " + tok, 0.1)

    curx, cury = [640, 400]   # 桌面壳的光标一开始在屏幕正中

    def move_to(tx, ty):
        nonlocal curx, cury
        while curx != tx or cury != ty:
            dx = max(-16, min(16, tx - curx))
            dy = max(-16, min(16, ty - cury))
            curx += dx
            cury += dy
            mon("mouse_move %d %d" % (dx, dy), 0.03)
        time.sleep(0.35)

    def press(btn=1):
        mon("mouse_button %d" % btn, 0.05)
        time.sleep(0.08)
        mon("mouse_button 0", 0.05)
        time.sleep(0.12)

    def dbl(tx, ty):
        move_to(tx, ty)
        time.sleep(0.25)
        press(1)
        press(1)

    if a.dclick:
        tx, ty = [int(v) for v in a.dclick.split(",")]
        time.sleep(0.8)
        dbl(tx, ty)
        time.sleep(3.5)

    if a.seq:
        time.sleep(0.8)
        for act in a.seq.split(";"):
            act = act.strip()
            if not act:
                continue
            parts = act.split()
            op = parts[0]
            if op == "move" and len(parts) >= 2:
                mx, my = [int(v) for v in parts[1].split(",")]
                move_to(mx, my)
            elif op == "click" and len(parts) >= 2:
                mx, my = [int(v) for v in parts[1].split(",")]
                move_to(mx, my)
                press(1)
            elif op == "rclick" and len(parts) >= 2:
                mx, my = [int(v) for v in parts[1].split(",")]
                move_to(mx, my)
                press(2)   # qemu monitor: 2 = 右键（PS/2 包里是 bit1）
            elif op == "drag" and len(parts) >= 3:
                p0 = parts[1].split(",")
                p1 = parts[2].split(",")
                move_to(int(p0[0]), int(p0[1]))
                time.sleep(0.2)
                mon("mouse_button 1", 0.05)
                time.sleep(0.2)
                move_to(int(p1[0]), int(p1[1]))
                time.sleep(0.3)
                mon("mouse_button 0", 0.05)
                time.sleep(0.3)
            elif op == "dclick" and len(parts) >= 2:
                mx, my = [int(v) for v in parts[1].split(",")]
                dbl(mx, my)
            elif op == "mon" and len(parts) >= 2:
                mon(" ".join(parts[1:]), 0.3)
            elif op == "wait" and len(parts) >= 2:
                time.sleep(float(parts[1]))
            elif op == "shot" and len(parts) >= 2:
                mon("screendump /tmp/qrun-step.ppm", 1.0)
                subprocess.run(["convert", "/tmp/qrun-step.ppm", parts[1]], check=False)
            elif op == "key" and len(parts) >= 2:
                for k in parts[1:]:
                    mon("sendkey " + k, 0.12)
            time.sleep(0.15)

    time.sleep(0.6)
    mon("screendump /tmp/qrun.ppm", 1.0)
    p.kill()
    time.sleep(0.3)
    subprocess.run(["convert", "/tmp/qrun.ppm", a.shot], check=False)
    if not a.keep:
        for f in ("/tmp/qrun.ppm", DISK):
            try:
                os.unlink(f)
            except OSError:
                pass
    log = open(a.log, "rb").read().decode("utf8", "replace") if os.path.exists(a.log) else ""
    sys.stdout.write(log[-2500:])


main()
