#!/usr/bin/env python3
"""Write-watchpoint probe for the vanishing kernel copy.

Stops the CPU at `rep movsd` (0x818d), removes the breakpoint, arms a
hardware WRITE WATCHPOINT on the copy destination (linear 0x100000, PG
is off so this is physical 0x100000), and continues. If the guest really
stores to the destination, the watchpoint fires inside the rep and we
dump the registers + the freshly written bytes. If it never fires, the
writes are going somewhere else entirely.

Usage: python3 scripts/probe_watch.py [watch_addr]
"""
import os
import socket
import subprocess
import sys
import time

QEMU = "/home/z/opt/root/usr/bin/qemu-system-x86_64"
LDSO = "/home/z/opt/root/lib/x86_64-linux-gnu/ld-linux-x86-64.so.2"
LIBS = "/home/z/opt/root/usr/lib/x86_64-linux-gnu:/home/z/opt/root/lib/x86_64-linux-gnu"
GDBPORT = 1234

BP_REP = 0x818D
WATCH = int(sys.argv[1], 16) if len(sys.argv) > 1 else 0x100000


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
        return {"RAX": r64(0), "RCX": r64(16), "RSI": r64(32),
                "RDI": r64(40), "RIP": r64(128)}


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
         "-serial", "file:build/s_watch.log", "-display", "none",
         "-no-reboot", "-S", "-gdb", f"tcp::{GDBPORT}"],
        env=dict(os.environ, LD_LIBRARY_PATH=LIBS),
        stdout=subprocess.DEVNULL, stderr=subprocess.STDOUT)
    time.sleep(1)

    r = connect()
    r.cmd("qSupported:")
    print("Z1 at rep:", r.cmd(f"Z1,{BP_REP:x},1"))
    r.send_packet("c")
    print("stop:", r.recv_packet())
    g = r.regs()
    print(f"@rep RSI=0x{g['RSI']:x} RDI=0x{g['RDI']:x} RCX=0x{g['RCX']:x}")
    r.cmd(f"z1,{BP_REP:x},1")                       # remove bp FIRST

    print(f"Z2 write-watch at 0x{WATCH:x},4:", r.cmd(f"Z2,{WATCH:x},4"))
    r.send_packet("c")
    sock.settimeout(8) if False else None
    try:
        r.s.settimeout(8)
        stop = r.recv_packet()
        print("WATCH FIRED:", stop)
        g = r.regs()
        print(f"  RSI=0x{g['RSI']:x} RDI=0x{g['RDI']:x} RCX=0x{g['RCX']:x} RIP=0x{g['RIP']:x}")
        d = r.cmd(f"m{WATCH:x},8")
        print("  mem at watch:", d)
        r.cmd(f"z2,{WATCH:x},4")
    except socket.timeout:
        print("WATCH NEVER FIRED within 8s -> the writes go elsewhere")
        r.s.settimeout(3)
        r.s.sendall(b"\x03")
        try:
            r.recv_packet()
        except Exception:
            pass
        g = r.regs()
        print(f"  state: RSI=0x{g['RSI']:x} RDI=0x{g['RDI']:x} RCX=0x{g['RCX']:x} RIP=0x{g['RIP']:x}")

    print("serial:", open("build/s_watch.log").read() if os.path.exists("build/s_watch.log") else "(none)")
    r.s.close()
    proc.terminate()
    try:
        proc.wait(timeout=5)
    except subprocess.TimeoutExpired:
        proc.kill()


if __name__ == "__main__":
    main()
