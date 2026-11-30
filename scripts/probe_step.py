#!/usr/bin/env python3
"""Micro-experiment: step three iterations of the copy rep movsd with
write-watchpoints armed on every candidate destination, to catch where
the stores actually land.

Candidates: 0x100000 (intended), 0x100100 (selector<<4 base theory),
0x0 (A20 wrap), 0x1FE60 / 0xFE60 (earlier scan artifacts), 0xFFFFC0.

Usage: python3 scripts/probe_step.py
"""
import os
import socket
import subprocess
import time

QEMU = "/home/z/opt/root/usr/bin/qemu-system-x86_64"
LDSO = "/home/z/opt/root/lib/x86_64-linux-gnu/ld-linux-x86-64.so.2"
LIBS = "/home/z/opt/root/usr/lib/x86_64-linux-gnu:/home/z/opt/root/lib/x86_64-linux-gnu"
GDBPORT = 1234

BP_REP = 0x818D
WATCHES = [0x100000, 0x100100, 0x0, 0x1FE60, 0xFE60, 0xFFFFC0]


class Rsp:
    def __init__(self, sock):
        self.s = sock

    def send_packet(self, data):
        cs = sum(data.encode()) & 0xFF
        self.s.sendall(f"${data}#{cs:02x}".encode())

    def recv_packet(self):
        buf = b""
        while True:
            chunk = self.s.recv(65536)
            if not chunk:
                raise ConnectionError("stub closed")
            buf += chunk
            while buf[:1] in (b"+", b"-"):
                buf = buf[1:]
            i = buf.find(b"$")
            j = buf.find(b"#", i)
            if i >= 0 and j >= 0 and j + 2 < len(buf):
                self.s.sendall(b"+")
                return buf[i + 1:j].decode()

    def cmd(self, data):
        self.send_packet(data)
        return self.recv_packet()

    def regs(self):
        raw = bytes.fromhex(self.cmd("g"))
        def r64(off):
            return int.from_bytes(raw[off:off + 8], "little")
        return {"RSI": r64(32), "RDI": r64(40), "RCX": r64(16), "RIP": r64(128)}

    def mem(self, addr, size):
        d = self.cmd(f"m{addr:x},{size:x}")
        return bytes.fromhex(d) if not d.startswith("E") else None


def connect():
    for _ in range(50):
        try:
            s = socket.create_connection(("127.0.0.1", GDBPORT), timeout=1)
            s.settimeout(20)
            return Rsp(s)
        except OSError:
            time.sleep(0.1)
    raise SystemExit("no gdb stub")


def main():
    subprocess.run(["pkill", "-f", "qemu-system-x86_64"], capture_output=True)
    time.sleep(1)
    proc = subprocess.Popen(
        [LDSO, "--library-path", LIBS, QEMU,
         "-L", "/home/z/opt/root/usr/share/seabios",
         "-L", "/home/z/opt/root/usr/share/qemu",
         "-machine", "accel=tcg",
         "-nic", "none", "-m", "512",
         "-drive", "file=build/tavrix.img,format=raw",
         "-serial", "file:build/s_step.log", "-display", "none",
         "-no-reboot", "-S", "-gdb", f"tcp::{GDBPORT}"],
        env=dict(os.environ, LD_LIBRARY_PATH=LIBS),
        stdout=subprocess.DEVNULL, stderr=subprocess.STDOUT)
    time.sleep(1)

    r = connect()
    r.cmd("qSupported:")
    print("Z1@rep:", r.cmd(f"Z1,{BP_REP:x},1"))
    r.send_packet("c")
    print("stop@rep:", r.recv_packet())
    r.cmd(f"z1,{BP_REP:x},1")

    for w in WATCHES:
        reply = r.cmd(f"Z2,{w:x},4")
        print(f"  Z2 @0x{w:x}: {reply}")

    for i in range(3):
        stop = r.cmd("s")
        g = r.regs()
        print(f"step {i+1}: {stop[:70]}")
        print(f"   RSI=0x{g['RSI']:x} RDI=0x{g['RDI']:x} RCX=0x{g['RCX']:x} RIP=0x{g['RIP']:x}")

    for w in WATCHES:
        r.cmd(f"z2,{w:x},4")

    print("dest reads:")
    for a, tag in ((0x100000, "0x100000"), (0x100100, "0x100100"), (0x10000, "0x10000")):
        d = r.mem(a, 8)
        print(f"  {tag}: {d.hex(' ') if d else 'err'}")
    print("serial:", open("build/s_step.log").read() if os.path.exists("build/s_step.log") else "(none)")

    r.s.close()
    proc.terminate()
    try:
        proc.wait(timeout=5)
    except subprocess.TimeoutExpired:
        proc.kill()


if __name__ == "__main__":
    main()
