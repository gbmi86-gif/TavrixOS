#!/usr/bin/env python3
"""Definitive probe of the TavrixOS kernel-copy sequence.

Runs build/tavrix.img in QEMU with BOTH a TCP HMP monitor and the gdb
stub. Hardware breakpoints stop the CPU right at `rep movsd` (0x818d)
and right after it completes (0x818f). At each stop we ask the HMP for
`info registers` (in 16-bit unreal mode this shows the REAL segment
cache bases - the end-state dump in 64-bit mode masked them) plus CR0
and A20, and we read the destination bytes through three independent
paths: HMP `xp` (raw physical), gdb `m` (linear), and the source buffer
for comparison.

Usage: python3 scripts/probe_copy.py
"""
import os
import socket
import subprocess
import time

QEMU = "/home/z/opt/root/usr/bin/qemu-system-x86_64"
LDSO = "/home/z/opt/root/lib/x86_64-linux-gnu/ld-linux-x86-64.so.2"
LIBS = "/home/z/opt/root/usr/lib/x86_64-linux-gnu:/home/z/opt/root/lib/x86_64-linux-gnu"
GDBPORT = 1234
MONPORT = 4444

BP_REP = 0x818D
BP_AFTER = 0x818F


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
        return {"RAX": r64(0), "RBX": r64(8), "RCX": r64(16),
                "RSI": r64(32), "RDI": r64(40), "RSP": r64(56), "RIP": r64(128)}


class Mon:
    def __init__(self, port):
        for _ in range(50):
            try:
                self.s = socket.create_connection(("127.0.0.1", port), timeout=1)
                break
            except OSError:
                time.sleep(0.1)
        self.s.settimeout(3)
        self.drain()

    def drain(self):
        out = b""
        try:
            while True:
                d = self.s.recv(65536)
                if not d:
                    break
                out += d
        except socket.timeout:
            pass
        return out.decode(errors="replace")

    def send(self, cmd):
        self.s.sendall((cmd + "\n").encode())
        time.sleep(0.4)
        return self.drain()


def connect_gdb():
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
         "-nic", "none", "-m", "512",
         "-drive", "file=build/tavrix.img,format=raw",
         "-serial", "file:build/s_probe.log", "-display", "none",
         "-no-reboot", "-S", "-gdb", f"tcp::{GDBPORT}",
         "-monitor", f"tcp:127.0.0.1:{MONPORT},server,nowait"],
        env=dict(os.environ, LD_LIBRARY_PATH=LIBS),
        stdout=subprocess.DEVNULL, stderr=subprocess.STDOUT)
    time.sleep(1)

    r = connect_gdb()
    r.cmd("qSupported:")
    mon = Mon(MONPORT)

    for label, bp in (("rep movsd", BP_REP), ("after rep", BP_AFTER)):
        print(f"--- Z1 at 0x{bp:x} ({label}):", r.cmd(f"Z1,{bp:x},1"))
    r.send_packet("c")

    print("=== stop #1 (at rep movsd) ===")
    print("stop:", r.recv_packet())
    g = r.regs()
    print(f"RSI=0x{g['RSI']:x} RDI=0x{g['RDI']:x} RCX=0x{g['RCX']:x}")
    regs = mon.send("info registers")
    for line in regs.splitlines():
        if any(k in line for k in ("RIP=", "CR0=", "EFER=", "ES =", "DS =",
                                   "SS =", "GDT=", "A20")):
            print("   ", line.strip())

    # let the full rep complete: continue to the after-rep breakpoint
    r.send_packet("c")
    print("=== stop #2 (after rep) ===")
    print("stop:", r.recv_packet())
    g = r.regs()
    print(f"RSI=0x{g['RSI']:x} RDI=0x{g['RDI']:x} RCX=0x{g['RCX']:x}")
    regs = mon.send("info registers")
    for line in regs.splitlines():
        if any(k in line for k in ("RIP=", "CR0=", "ES =", "DS =", "A20")):
            print("   ", line.strip())

    print("=== destination reads (three paths) ===")
    print("HMP xp 0x100000 :", mon.send("xp /8bx 0x100000").splitlines()[-3:])
    print("HMP xp 0x10000  :", mon.send("xp /8bx 0x10000").splitlines()[-3:])
    for addr, tag in ((0x100000, "linear 0x100000"), (0x10000, "linear 0x10000")):
        d = r.cmd(f"m{addr:x},8")
        print(f"gdb m {tag:16}:", d[:24])

    for bp in (BP_REP, BP_AFTER):
        r.cmd(f"z1,{bp:x},1")
    print("=== continue boot, then final state ===")
    r.send_packet("c")
    time.sleep(6)
    sock, _ = None, None
    # interrupt again for a final snapshot
    r.s.sendall(b"\x03")
    try:
        r.recv_packet()
    except Exception as e:
        print("int race:", e)
    g = r.regs()
    print(f"final RIP=0x{g['RIP']:x} RAX=0x{g['RAX']:x}")
    regs = mon.send("info registers")
    for line in regs.splitlines():
        if any(k in line for k in ("RIP=", "CR0=", "CR3=", "A20")):
            print("   ", line.strip())
    print("serial:", open("build/s_probe.log").read() if os.path.exists("build/s_probe.log") else "(none)")

    r.s.close()
    proc.terminate()
    try:
        proc.wait(timeout=5)
    except subprocess.TimeoutExpired:
        proc.kill()


if __name__ == "__main__":
    main()
