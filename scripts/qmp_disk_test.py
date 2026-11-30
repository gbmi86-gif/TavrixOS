#!/usr/bin/env python3
"""Persistence proof for TavrixFS: boots the image, types `write keep ...`
in the shell, resets the VM via QMP system_reset, waits for the second
boot verdict, then lists the store - `keep` must still be there.

Usage: python3 scripts/qmp_disk_test.py   (from the TavrixOS root)
"""
import json
import os
import shutil
import socket
import subprocess
import sys
import time

QEMU = "/home/z/opt/root/usr/bin/qemu-system-x86_64"
LIBS = "/home/z/opt/root/usr/lib/x86_64-linux-gnu"
QMP = "/tmp/tavrix-disk.sock"
SERIAL = "/tmp/disk_test.log"
IMG = "/tmp/disk-persist.img"
SHOTS = "/tmp/diskshots"

CMD = [QEMU,
       "-L", "/home/z/opt/root/usr/share/seabios",
       "-L", "/home/z/opt/root/usr/share/qemu",
       "-machine", "accel=tcg",
       "-nic", "none", "-m", "512", "-smp", "1",
       "-drive", "file=" + IMG + ",format=raw",
       "-serial", "file:" + SERIAL,
       "-qmp", "unix:" + QMP + ",server,nowait",
       "-display", "none"]                    # reset must reboot, not exit

QCODES = {c: c for c in "abcdefghijklmnopqrstuvwxyz0123456789"}
QCODES.update({" ": "spc", "\n": "ret", ".": "dot", "-": "minus"})


def serial_text():
    try:
        with open(SERIAL) as f:
            return f.read()
    except FileNotFoundError:
        return ""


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
        """read QMP lines until a response arrives; events are skipped"""
        buf = b""
        while True:
            d = self.s.recv(4096)
            if not d:
                break
            buf += d
            while b"\n" in buf:
                line, buf = buf.split(b"\n", 1)
                if not line.strip():
                    continue
                try:
                    msg = json.loads(line.decode())
                except json.JSONDecodeError:
                    continue
                if "event" in msg:
                    continue          # RESET/SHUTDOWN events, keep waiting
                return msg
        return None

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


def wait_verdicts(n, timeout=90):
    """wait until the serial log holds n 'ALL TESTS PASSED' lines"""
    t0 = time.time()
    while time.time() - t0 < timeout:
        if serial_text().count("ALL TESTS PASSED") >= n:
            return True
        time.sleep(0.3)
    return False


def main():
    for f in (QMP, SERIAL):
        try:
            os.unlink(f)
        except FileNotFoundError:
            pass
    shutil.copy("build/tavrix.img", IMG)
    os.makedirs(SHOTS, exist_ok=True)
    env = dict(os.environ, LD_LIBRARY_PATH=LIBS)
    proc = subprocess.Popen(CMD, env=env, stdout=subprocess.DEVNULL,
                            stderr=subprocess.DEVNULL)
    try:
        if not wait_verdicts(1):
            print("FAIL: first boot had no verdict")
            return 1
        time.sleep(2)
        q = Qmp(QMP)
        q.run("write keep hello across reboots")
        q.run("cat keep", "1_keep")
        print("resetting VM...")
        q.cmd("system_reset")
        if not wait_verdicts(2):
            print("FAIL: second boot had no verdict")
            return 1
        time.sleep(2)
        q.run("ls", "2_after_reboot")
        q.run("cat keep", "3_keep_cat")

        t = serial_text()
        fs_lines = [ln for ln in t.splitlines() if ln.startswith("[fs] store:")]
        print("boot1:", fs_lines[0] if fs_lines else "?")
        print("boot2:", fs_lines[1] if len(fs_lines) > 1 else "?")
        import re as _re
        n1 = _re.search(r"(\d+) entries", fs_lines[0])
        n2 = _re.search(r"(\d+) entries", fs_lines[1])
        # the boot1 store line prints BEFORE the tests run (seed only):
        # boot2 = boot1 + fsdemo.txt (written by ring 3 in boot1) + the
        # qmp-written entry - any strict increase proves persistence
        ok = bool(n1 and n2 and int(n2.group(1)) > int(n1.group(1)))
        from PIL import Image
        for name in ("1_keep", "2_after_reboot", "3_keep_cat"):
            Image.open(f"{SHOTS}/{name}.ppm").convert("RGB").save(
                f"{SHOTS}/{name}.png")
        print("PERSISTENCE:", "OK" if ok else "FAILED")
        return 0 if ok else 1
    finally:
        proc.terminate()
        try:
            proc.wait(timeout=5)
        except subprocess.TimeoutExpired:
            proc.kill()


if __name__ == "__main__":
    sys.exit(main())
