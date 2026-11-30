#!/usr/bin/env python3
"""Visual mouse test for TavrixOS: boots the kernel with an HMP monitor,
injects PS/2 mouse events (move / right-click / drag) and takes
screendumps; then asserts on pixel diffs that the cursor moved, the
right-click info popup opened and closed cleanly, and the welcome panel
was dragged to a new origin.

Usage: python3 scripts/mouse_visual_test.py   (from the TavrixOS root)
"""
import json
import os
import socket
import subprocess
import sys
import time

from PIL import Image, ImageChops

QEMU = "/home/z/opt/root/usr/bin/qemu-system-x86_64"
LIBS = "/home/z/opt/root/usr/lib/x86_64-linux-gnu"
QMP = "/tmp/tavrix-mouse.sock"
SERIAL = "/tmp/mouse_visual.log"
SHOTS = "/tmp/mshots"

# grid geometry for 800x600 VBE mode (80x25 cells of 8x16 centered)
GOX, GOY = 80, 100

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
    """QMP client: relative mouse events route to the PS/2 device even
    with -display none (plain HMP mouse_move does not)."""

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
        self.recvmsg()                      # greeting banner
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
        # drain stale async-event lines so replies stay in sync
        self.s.settimeout(0.1)
        try:
            while True:
                self.s.recv(65536)
        except socket.timeout:
            pass
        self.s.settimeout(5)
        msg = {"execute": name}
        if data:
            msg["arguments"] = data
        self.s.sendall((json.dumps(msg) + "\n").encode())
        time.sleep(0.06)
        resp = self.recvmsg()
        if os.environ.get("QMPVERBOSE"):
            print("QMP:", name, "->", resp)
        if resp and "error" in resp:
            print("QMP ERROR:", name, resp["error"])
        return resp

    def rel(self, dx, dy):
        evs = []
        if dx:
            evs.append({"type": "rel", "data": {"axis": "x", "value": dx}})
        if dy:
            evs.append({"type": "rel", "data": {"axis": "y", "value": dy}})
        if evs:
            self.cmd("input-send-event", events=evs)

    def btn(self, down, which):
        self.cmd("input-send-event", events=[
            {"type": "btn", "data": {"down": down, "button": which}}])

    def shot(self, name):
        self.cmd("screendump", filename=SHOTS + "/" + name + ".ppm")
        time.sleep(0.3)


def diff_count(a, b, box=None):
    da = Image.open(a).convert("RGB")
    db = Image.open(b).convert("RGB")
    d = ImageChops.difference(da, db)
    if box:
        d = d.crop(box)
    bbox = d.getbbox()
    if not bbox:
        return 0
    hist = d.convert("L").histogram()
    return sum(hist[8:])          # pixels with meaningful change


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
            print("FAIL: boot verdict never arrived")
            return 1
        time.sleep(2.0)            # desktop + 16 ms mouse tick running
        m = Qmp(QMP)

        m.shot("1_base")
        m.rel(120, 40)                 # -> (440, 240) over the panel
        time.sleep(0.4)
        m.shot("2_moved")

        # right-click popup: open, verify, close, verify clean erase
        m.btn(True, "right")
        m.btn(False, "right")
        time.sleep(0.4)
        m.shot("3_popup")

        m.btn(True, "right")
        m.btn(False, "right")
        time.sleep(0.4)
        m.shot("4_closed")

        # drag the panel: press on the title row (cell r4), shift up-left
        m.rel(-116, -68)               # -> (324, 172) = title row, col 30
        time.sleep(0.4)
        m.btn(True, "left")
        time.sleep(0.1)
        m.rel(-24, -16)                # grab moves panel to ~(2, 5)
        time.sleep(0.4)
        m.btn(False, "left")
        time.sleep(0.4)
        m.shot("5_dragged")

        fails = []
        # the live clock digits change between any two shots, so always
        # crop out the top bar (row 0) and the taskbar (row 24)
        BODY = (0, 116, 800, 484)

        d_move = diff_count(SHOTS + "/1_base.ppm", SHOTS + "/2_moved.ppm")
        if d_move < 140:
            fails.append(f"cursor did not visibly move (diff={d_move})")

        d_pop = diff_count(SHOTS + "/2_moved.ppm", SHOTS + "/3_popup.ppm",
                           box=(80, 110, 320, 200))
        if d_pop < 400:
            fails.append(f"right-click popup did not open (diff={d_pop})")

        # clean close = body returns to the pre-popup baseline
        d_close = diff_count(SHOTS + "/2_moved.ppm", SHOTS + "/4_closed.ppm",
                             box=BODY)
        if d_close > 80:
            fails.append(f"popup close left artifacts (diff={d_close})")

        d_drag = diff_count(SHOTS + "/4_closed.ppm", SHOTS + "/5_dragged.ppm")
        if d_drag < 8000:
            fails.append(f"panel drag produced no visible move (diff={d_drag})")

        for name in ("2_moved", "3_popup", "5_dragged"):
            Image.open(f"{SHOTS}/{name}.ppm").save(f"{SHOTS}/{name}.png")

        print(f"diffs: move={d_move} popup={d_pop} close={d_close} drag={d_drag}")
        if fails:
            for f in fails:
                print("FAIL:", f)
            return 1
        print("VISUAL MOUSE TEST: PASS")
        return 0
    finally:
        proc.terminate()
        try:
            proc.wait(timeout=5)
        except subprocess.TimeoutExpired:
            proc.kill()


if __name__ == "__main__":
    sys.exit(main())
