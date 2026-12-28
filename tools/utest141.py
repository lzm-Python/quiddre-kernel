#!/usr/bin/env python3
"""b141 热插拔测试：开机空控制器 → device_add 插键盘 → QMP 发键 → device_del 拔掉。"""
import argparse, json, os, socket, subprocess, time

ROOT = "/home/user/local"


def sock_talk(path, cmds, skip_greeting=False):
    s = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
    s.connect(path)
    f = s.makefile("rwb")
    if not skip_greeting:
        f.readline()
        f.write(b'{"execute":"qmp_capabilities"}\r\n')
        f.flush()
        f.readline()
    out = []
    for c in cmds:
        f.write((json.dumps(c) + "\r\n").encode())
        f.flush()
        out.append(json.loads(f.readline() or b"{}"))
    s.close()
    return out


def hmp(path, cmd, wait=0.15):
    s = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
    s.connect(path)
    time.sleep(0.15)
    s.sendall((cmd + "\n").encode())
    time.sleep(wait)
    s.close()


def qmp_key(path, qcode):
    sock_talk(path, [
        {"execute": "input-send-event", "arguments": {"events": [
            {"type": "key", "data": {"down": True, "key": {"type": "qcode", "data": qcode}}}]}},
        {"execute": "input-send-event", "arguments": {"events": [
            {"type": "key", "data": {"down": False, "key": {"type": "qcode", "data": qcode}}}]}},
    ])


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--iso", required=True)
    ap.add_argument("--diskimg", required=True)
    ap.add_argument("--log", default="/tmp/u141.log")
    a = ap.parse_args()
    open(a.log, "w").close()
    for p in ("/tmp/qmp141.sock", "/tmp/hmp141.sock"):
        try:
            os.unlink(p)
        except OSError:
            pass
    env = dict(os.environ)
    env["QEMU_MODULE_DIR"] = ROOT + "/root/usr/lib/x86_64-linux-gnu/qemu"
    env["QEMU_DATADIR"] = ROOT + "/root/usr/share/qemu"
    qemu = ["qemu-system-x86_64", "-L", ROOT + "/root/usr/share/qemu", "-nic", "none",
            "-M", "pc", "-cdrom", a.iso,
            "-drive", "file=%s,format=raw,if=ide,index=0,file.locking=off" % a.diskimg,
            "-device", "nec-usb-xhci,id=xhci",
            "-cpu", "qemu64", "-m", "256M",
            "-serial", "file:%s" % a.log,
            "-vnc", ":9",
            "-monitor", "unix:/tmp/hmp141.sock,server,nowait",
            "-qmp", "unix:/tmp/qmp141.sock,server,nowait",
            "-no-reboot", "-rtc", "base=utc,clock=host"]
    p = subprocess.Popen(qemu, stdout=subprocess.DEVNULL, env=env)
    time.sleep(10)
    print("== hotplug kbd ==")
    hmp("/tmp/hmp141.sock", "device_add usb-kbd,bus=xhci.0,port=1,id=kbd9")
    time.sleep(8)
    print("== keys ==")
    for k in ("a", "b", "c"):
        qmp_key("/tmp/qmp141.sock", k)
        time.sleep(0.4)
    time.sleep(4)
    print("== unplug ==")
    hmp("/tmp/hmp141.sock", "device_del kbd9")
    time.sleep(4)
    p.terminate()
    try:
        p.wait(5)
    except subprocess.TimeoutExpired:
        p.kill()


if __name__ == "__main__":
    main()
