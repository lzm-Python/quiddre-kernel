#!/usr/bin/env python3
"""b139 专用：往指定的 USB 键盘发键（QMP input-send-event），验证 ring3 驱动收到报告。

HMP 的 sendkey 只会走 PS/2 那条老路，USB 键盘收不到；要指定设备只能走 QMP。
"""
import argparse, json, os, socket, subprocess, sys, time

ROOT = "/home/user/local"


def qmp(sock_path, cmds, wait_first=True):
    s = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
    s.connect(sock_path)
    f = s.makefile("rwb")

    def read():
        line = f.readline()
        return json.loads(line) if line else {}

    read()  # greeting
    f.write((json.dumps({"execute": "qmp_capabilities"}) + "\r\n").encode())
    f.flush()
    read()
    for c in cmds:
        f.write((json.dumps(c) + "\r\n").encode())
        f.flush()
        r = read()
        print("QMP", json.dumps(r, ensure_ascii=False))
    s.close()


def qmp_rel(qmp_path, dx, dy):
    qmp(qmp_path, [
        {"execute": "input-send-event", "arguments": {"events": [
            {"type": "rel", "data": {"axis": "x", "value": dx}}]}},
        {"execute": "input-send-event", "arguments": {"events": [
            {"type": "rel", "data": {"axis": "y", "value": dy}}]}},
    ])


def qmp_btn(qmp_path, down):
    qmp(qmp_path, [
        {"execute": "input-send-event", "arguments": {"events": [
            {"type": "btn", "data": {"down": down, "button": "left"}}]}},
    ])


def qmp_no_dev(qmp_path, qcode):
    qmp(qmp_path, [
        {"execute": "input-send-event", "arguments": {"events": [
            {"type": "key", "data": {"down": True, "key": {"type": "qcode", "data": qcode}}}]}},
        {"execute": "input-send-event", "arguments": {"events": [
            {"type": "key", "data": {"down": False, "key": {"type": "qcode", "data": qcode}}}]}},
    ])


def hmp(sock_path, cmd):
    s = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
    s.connect(sock_path)
    time.sleep(0.2)
    s.sendall((cmd + "\n").encode())
    time.sleep(0.2)
    s.close()


def send_key(qmp_path, device, qcode, hold=0.08):
    qmp(qmp_path, [
        {"execute": "input-send-event", "arguments": {"device": device, "events": [
            {"type": "key", "data": {"down": True, "key": {"type": "qcode", "data": qcode}}}]}},
        {"execute": "input-send-event", "arguments": {"device": device, "events": [
            {"type": "key", "data": {"down": False, "key": {"type": "qcode", "data": qcode}}}]}},
    ])
    time.sleep(hold)


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--iso", required=True)
    ap.add_argument("--diskimg", required=True)
    ap.add_argument("--log", default="/tmp/u139.log")
    ap.add_argument("--device", default="kbd1")
    ap.add_argument("--keys", default="a b c")
    ap.add_argument("--extra", default="usb-mouse,bus=xhci.0,port=2,id=ms1")
    ap.add_argument("--mode", default="key")
    ap.add_argument("--bootwait", type=float, default=14.0)
    a = ap.parse_args()

    open(a.log, "w").close()
    for p in ("/tmp/qmp139.sock", "/tmp/hmp139.sock"):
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
            "-device", a.extra, "-device", "usb-kbd,bus=xhci.0,port=1,id=kbd1",
            "-cpu", "qemu64", "-m", "256M",
            "-serial", "file:%s" % a.log,
            "-vnc", ":9",
            "-monitor", "unix:/tmp/hmp139.sock,server,nowait",
            "-qmp", "unix:/tmp/qmp139.sock,server,nowait",
            "-no-reboot", "-rtc", "base=utc,clock=host"]
    p = subprocess.Popen(qemu, stdout=subprocess.DEVNULL, env=env)
    time.sleep(a.bootwait)
    if a.mode == "mouse":
        for n in range(12):
            try:
                qmp_rel("/tmp/qmp139.sock", 12, 9)
                print("rel", n)
            except Exception as e:
                print("rel failed", e)
            time.sleep(0.15)
        try:
            qmp_btn("/tmp/qmp139.sock", True)
            time.sleep(0.15)
            qmp_btn("/tmp/qmp139.sock", False)
        except Exception as e:
            print("btn failed", e)
        time.sleep(14)
        p.terminate()
        try:
            p.wait(5)
        except subprocess.TimeoutExpired:
            p.kill()
        return
    for k in a.keys.split():
        try:
            qmp_no_dev("/tmp/qmp139.sock", k)
            print("sent", k)
            time.sleep(0.4)
        except Exception as e:
            print("send failed", k, e)
    time.sleep(16)
    p.terminate()
    try:
        p.wait(5)
    except subprocess.TimeoutExpired:
        p.kill()


if __name__ == "__main__":
    main()
