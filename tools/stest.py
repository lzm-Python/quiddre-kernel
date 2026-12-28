#!/usr/bin/env python3
"""串口下行验证：起 QEMU（串口接 TCP）-> 从 socket 往 guest 灌 "run mtest" -> 看回显与结果。

用法：python3 tools/stest.py <iso> [要敲的命令]
"""
import os
import re
import socket
import subprocess
import sys
import time

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
PORT = 5571


def main():
    iso = sys.argv[1] if len(sys.argv) > 1 else os.path.join(ROOT, "qk-selftest-b132.iso")
    cmd = sys.argv[2] if len(sys.argv) > 2 else "run mtest"
    disk = "/tmp/stest.img"
    subprocess.run(["cp", os.path.join(ROOT, "build/qfs.img"), disk], check=True)
    env = dict(os.environ)
    env["QEMU_MODULE_DIR"] = "/home/user/local/root/usr/lib/x86_64-linux-gnu/qemu"
    env["QEMU_DATADIR"] = "/home/user/local/root/usr/share/qemu"
    qargs = ["-M", "q35", "-cdrom", iso,
             "-drive", "file=%s,format=raw,if=none,id=d0,file.locking=off" % disk,
             "-device", "ide-hd,drive=d0,bus=ide.0"]
    p = subprocess.Popen(
        ["qemu-system-x86_64", "-L", "/home/user/local/root/usr/share/qemu", "-nic", "none"] + qargs +
        ["-cpu", "qemu64", "-m", "256M",
         "-serial", "tcp:127.0.0.1:%d,server=on,wait=off" % PORT, "-display", "none",
         "-monitor", "none", "-no-reboot", "-rtc", "base=utc,clock=host"],
        stdout=subprocess.DEVNULL, stderr=subprocess.PIPE, env=env)
    buf = b""
    try:
        for _ in range(60):
            time.sleep(0.5)
            try:
                s = socket.create_connection(("127.0.0.1", PORT), timeout=1)
                break
            except OSError:
                s = None
        if not s:
            print("串口 socket 连不上")
            return 2
        s.settimeout(1)
        t0 = time.time()
        sent = False
        while time.time() - t0 < 80:
            try:
                d = s.recv(65536)
                if d:
                    buf += d
            except socket.timeout:
                pass
            if not sent and time.time() - t0 > 15:
                s.sendall(cmd.encode() + b"\r")
                sent = True
            if b"[mtest]" in buf and sent:
                time.sleep(3)
                try:
                    d = s.recv(65536)
                    if d:
                        buf += d
                except socket.timeout:
                    pass
                break
        s.close()
    finally:
        p.terminate()
        try:
            p.wait(timeout=5)
        except Exception:
            p.kill()

    txt = buf.decode("utf-8", "replace")
    hit = "[mtest]" in txt
    print("输入通路:", "通" if hit else "不通")
    for line in txt.splitlines():
        if "[mtest]" in line or "自检" in line:
            print("  ", line.strip()[:100])
    ok = hit
    print("判定：", "通过" if ok else "不通过")
    return 0 if ok else 2


if __name__ == "__main__":
    sys.exit(main())
