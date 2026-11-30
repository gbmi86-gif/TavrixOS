#!/usr/bin/env python3
"""Probe: type 'mouse' + Enter via QMP key events, screenshot the shell
output. Tells us (a) IRQ1/keyboard path works from QMP injection and
(b) how many PS/2 mouse packets the driver has seen so far.
"""
import json
import os
import socket
import subprocess
import sys
import time

QEMU = "/home/z/opt/root/usr/bin/qemu-system-x86_64"
LIBS = "/home/z/opt/root/usr/lib/x86_64-linux-gnu"
QMP = "/tmp/tavrix-probe.sock"
SERIAL = "/tmp/probe.log"

CMD = [
    QEMU,
    "-L", "/home/z/opt/root/usr/share/seabios",
    "-L", "/home/z/opt/root/usr/share/qemu",
    "-machine", "accel=tcg",
    "-nic", "none", "-m", "512", "-smp", "1",
    "-drive", "file=build/tavrix.img,format=raw",
    "-serial", "file:" + SERIAL,
    "-qmp", "unix:" + QMP + ",server,nowait",
    "-display", "none", "-no-reboot",
]

QCODES = {"m": "m", "o": "o", "u": "u", "s": "s", "e": "e", "\n": "ret",
          " ": "spc"}


def wait_for(path, needle, timeout=45):
    t0 = time.time()
    while time.time() - t0 < timeout:
        try:
            with open(path) as f:
                if needle in f.read():
                    return True
        except FileNotFoundError:
            pass
        time.sleep(0.3)
    return False


class Qmp:
    def __init__(self, path):
        for _ in range(100):
            try:
                self.s = socket.socket(socket.AF_UNIX)
                self.s.connect(path)
                break
            except OSError:
                time.sleep(0.2)
        self.s.settimeout(5)
        self.recvmsg()
        self.cmd("qmp_capabilities")

    def recvmsg(self):
        buf = b""
        while b"\n" not in buf:
            d = self.s.recv(4096)
            if not d:
                break
            buf += d
        return json.loads(buf.decode()) if buf.strip() else None

    def cmd(self, name, **data):
        msg = {"execute": name}
        if data:
            msg["arguments"] = data
        self.s.sendall((json.dumps(msg) + "\n").encode())
        time.sleep(0.05)
        return self.recvmsg()

    def type(self, text):
        evs = []
        for ch in text:
            q = QCODES.get(ch)
            if not q:
                continue
            evs.append({"type": "key",
                        "data": {"down": True,
                                 "key": {"type": "qcode", "data": q}}})
            evs.append({"type": "key",
                        "data": {"down": False,
                                 "key": {"type": "qcode", "data": q}}})
        self.cmd("input-send-event", events=evs)

    def shot(self, name):
        self.cmd("screendump", filename=name)
        time.sleep(0.4)


def main():
    for f in (SERIAL, QMP):
        try:
            os.unlink(f)
        except FileNotFoundError:
            pass
    env = dict(os.environ, LD_LIBRARY_PATH=LIBS)
    proc = subprocess.Popen(CMD, env=env, stdout=subprocess.DEVNULL,
                            stderr=subprocess.DEVNULL)
    try:
        if not wait_for(SERIAL, "ALL TESTS PASSED"):
            print("FAIL: no boot verdict")
            return 1
        time.sleep(2.0)
        q = Qmp(QMP)
        # some mouse movement first, so packets accumulate if they flow
        for _ in range(5):
            q.cmd("input-send-event", events=[
                {"type": "rel", "data": {"axis": "x", "value": 40}},
                {"type": "rel", "data": {"axis": "y", "value": 20}}])
            time.sleep(0.1)
        q.type("mouse\n")
        time.sleep(0.8)
        q.shot("/tmp/probe_shot.ppm")
        from PIL import Image
        Image.open("/tmp/probe_shot.ppm").save("/tmp/probe_shot.png")
        print("done - read /tmp/probe_shot.png")
        return 0
    finally:
        proc.terminate()
        try:
            proc.wait(timeout=5)
        except subprocess.TimeoutExpired:
            proc.kill()


if __name__ == "__main__":
    sys.exit(main())
