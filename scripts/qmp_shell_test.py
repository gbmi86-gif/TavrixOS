#!/usr/bin/env python3
"""Shell session test for the TavrixOS ramfs: types an ls/cat/write/rm
sequence into the guest shell via QMP key events, taking a screendump
after each command. The terminal shows the last ~6 output lines, so the
shots capture each command's result in turn.

Usage: python3 scripts/qmp_shell_test.py   (from the TavrixOS root)
"""
import json
import os
import socket
import subprocess
import sys
import time

QEMU = "/home/z/opt/root/usr/bin/qemu-system-x86_64"
LIBS = "/home/z/opt/root/usr/lib/x86_64-linux-gnu"
QMP = "/tmp/tavrix-shell.sock"
SERIAL = "/tmp/shell_test.log"
SHOTS = "/tmp/shshots"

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

QCODES = {c: c for c in
          "abcdefghijklmnopqrstuvwxyz0123456789"}
QCODES.update({" ": "spc", "\n": "ret", ".": "dot", "-": "minus",
               "/": "slash", "=": "equal"})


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
        else:
            raise RuntimeError("qmp socket never appeared")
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
        resp = self.recvmsg()
        if resp and "error" in resp:
            print("QMP ERROR:", name, resp["error"])
        return resp

    def type(self, text):
        # one key per QMP call with a small gap: the QEMU PS/2 device
        # queue is shallow (~16 bytes) and a single burst event list
        # drops everything past it under tcg - real keyboards never do
        # this, so pacing is a test-harness concern, not a kernel one
        for ch in text:
            q = QCODES.get(ch)
            if not q:
                continue
            self.cmd("input-send-event", events=[
                {"type": "key",
                 "data": {"down": True,
                          "key": {"type": "qcode", "data": q}}},
                {"type": "key",
                 "data": {"down": False,
                          "key": {"type": "qcode", "data": q}}}])
            time.sleep(0.02)

    def run(self, line, shot=None):
        self.type(line + "\n")
        time.sleep(0.6)
        if shot:
            self.cmd("screendump", filename=SHOTS + "/" + shot + ".ppm")
            time.sleep(0.2)


def main():
    for f in (SERIAL, QMP):
        try:
            os.unlink(f)
        except FileNotFoundError:
            pass
    os.makedirs(SHOTS, exist_ok=True)
    env = dict(os.environ, LD_LIBRARY_PATH=LIBS)
    proc = subprocess.Popen(CMD, env=env, stdout=subprocess.DEVNULL,
                            stderr=subprocess.DEVNULL)
    try:
        if not wait_for(SERIAL, "ALL TESTS PASSED"):
            print("FAIL: no boot verdict")
            return 1
        time.sleep(2.0)
        q = Qmp(QMP)
        q.run("ls", "1_ls")
        q.run("cat sysinfo", "2_sysinfo")
        q.run("write note hello from the tavrix ramfs")
        q.run("cat note", "3_note")
        q.run("rm note")
        q.run("ls", "4_after_rm")
        from PIL import Image
        for n in ("1_ls", "2_sysinfo", "3_note", "4_after_rm"):
            Image.open(f"{SHOTS}/{n}.ppm").convert("RGB").save(
                f"{SHOTS}/{n}.png")
        print("done - shots in", SHOTS)
        return 0
    finally:
        proc.terminate()
        try:
            proc.wait(timeout=5)
        except subprocess.TimeoutExpired:
            proc.kill()


if __name__ == "__main__":
    sys.exit(main())
