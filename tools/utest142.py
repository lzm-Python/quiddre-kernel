#!/usr/bin/env python3
"""b142：两个设备同时插着（键盘 + 鼠标），拔掉鼠标后键盘还能用。"""
import argparse, json, os, socket, subprocess, time

ROOT = "/home/user/local"


def qmp(path, cmds):
    s = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
    s.connect(path)
    f = s.makefile("rwb")
    f.readline()
    f.write(b'{"execute":"qmp_capabilities"}\r\n')
    f.flush()
    f.readline()
    for c in cmds:
        f.write((json.dumps(c) + "\r\n").encode())
        f.flush()
        f.readline()
    s.close()


def key(path, qcode):
    qmp(path, [
        {"execute": "input-send-event", "arguments": {"events": [
            {"type": "key", "data": {"down": True, "key": {"type": "qcode", "data": qcode}}}]}}])
    qmp(path, [
        {"execute": "input-send-event", "arguments": {"events": [
            {"type": "key", "data": {"down": False, "key": {"type": "qcode", "data": qcode}}}]}}])


def rel(path, dx, dy):
    qmp(path, [{"execute": "input-send-event", "arguments": {"events": [
        {"type": "rel", "data": {"axis": "x", "value": dx}}]}}])
    qmp(path, [{"execute": "input-send-event", "arguments": {"events": [
        {"type": "rel", "data": {"axis": "y", "value": dy}}]}}])


def hmp(path, cmd, wait=0.2):
    s = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
    s.connect(path)
    time.sleep(0.15)
    s.sendall((cmd + "\n").encode())
    time.sleep(wait)
    s.close()


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--iso", required=True)
    ap.add_argument("--diskimg", required=True)
    ap.add_argument("--log", default="/tmp/u142.log")
    a = ap.parse_args()
    open(a.log, "w").close()
    for p in ("/tmp/qmp142.sock", "/tmp/hmp142.sock"):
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
            "-monitor", "unix:/tmp/hmp142.sock,server,nowait",
            "-qmp", "unix:/tmp/qmp142.sock,server,nowait",
            "-no-reboot", "-rtc", "base=utc,clock=host"]
    p = subprocess.Popen(qemu, stdout=subprocess.DEVNULL, env=env)
    time.sleep(10)
    print("== add kbd + mouse ==")
    hmp("/tmp/hmp142.sock", "device_add usb-kbd,bus=xhci.0,port=1,id=kbd2")
    hmp("/tmp/hmp142.sock", "device_add usb-mouse,bus=xhci.0,port=2,id=ms2")
    time.sleep(8)
    print("== keys + moves ==")
    for k in ("a", "b"):
        key("/tmp/qmp142.sock", k)
        time.sleep(0.3)
    for n in range(6):
        rel("/tmp/qmp142.sock", 15, 10)
        time.sleep(0.15)
    time.sleep(3)
    print("== unplug mouse, keys again ==")
    hmp("/tmp/hmp142.sock", "device_del ms2")
    time.sleep(4)
    for k in ("c", "d"):
        key("/tmp/qmp142.sock", k)
        time.sleep(0.3)
    time.sleep(4)
    p.terminate()
    try:
        p.wait(5)
    except subprocess.TimeoutExpired:
        p.kill()


if __name__ == "__main__":
    main()
