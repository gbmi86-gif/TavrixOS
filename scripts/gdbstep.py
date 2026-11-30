#!/usr/bin/env python3
"""Single-step the stage2 kernel-copy sequence through QEMU's GDB stub.

The flat kernel copy (rep movsd, phys 0x10000 -> 0x100000) was observed
landing at phys 0xFE60 instead. This tool sets software breakpoints on

    0x8178  mov edi, KERNEL_PHYS      (before the destination load)
    0x818d  rep movsd                 (the copy itself)

and after every stop prints RSI/RDI/ECX/RIP plus the stage2 variables
copied (0x831c) and chunk_len (0x8318), then steps through the sequence
and finally verifies where the bytes really went.

Usage: python3 scripts/gdbstep.py
"""
import os
import socket
import subprocess
import time

QEMU = "/home/z/opt/root/usr/bin/qemu-system-x86_64"
LIBS = "/home/z/opt/root/usr/lib/x86_64-linux-gnu"
PORT = 1234

BP_EDI = 0x8178                    # mov edi, KERNEL_PHYS
BP_REP = 0x818D                    # rep movsd
VAR_COPIED = 0x831C
VAR_CHUNK = 0x8318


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
                raise ConnectionError("gdb stub closed")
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

    def read_mem(self, addr, size):
        r = self.cmd(f"m{addr:x},{size:x}")
        return bytes.fromhex(r) if not r.startswith("E") else None

    def regs(self):
        raw = bytes.fromhex(self.cmd("g"))
        def r64(off):
            return int.from_bytes(raw[off:off + 8], "little")
        return {"RAX": r64(0), "RBX": r64(8), "RCX": r64(16), "RDX": r64(24),
                "RSI": r64(32), "RDI": r64(40), "RBP": r64(48), "RSP": r64(56),
                "RIP": r64(128)}


def main():
    proc = subprocess.Popen(
        [QEMU, "-L", "/home/z/opt/root/usr/share/seabios",
         "-L", "/home/z/opt/root/usr/share/qemu", "-nic", "none",
         "-m", "512", "-drive", "file=build/tavrix.img,format=raw",
         "-serial", "file:build/s_gdbstep.log", "-display", "none",
         "-no-reboot", "-S", "-gdb", f"tcp::{PORT}"],
        env=dict(os.environ, LD_LIBRARY_PATH=LIBS),
        stdout=subprocess.DEVNULL, stderr=subprocess.STDOUT)

    for _ in range(50):
        try:
            sock = socket.create_connection(("127.0.0.1", PORT), timeout=1)
            break
        except OSError:
            time.sleep(0.1)
    r = Rsp(sock)
    r.cmd("qSupported:")

    # NOTE: software breakpoints (Z0) cannot be used here: the stub plants
    # int3 into guest RAM BEFORE the BIOS has loaded stage2, and the int13h
    # load then overwrites it. Hardware breakpoints (Z1) survive.
    print("breakpoint Z1 at 0x%x (mov edi):" % BP_EDI, r.cmd(f"Z1,{BP_EDI:x},1"))
    r.send_packet("c")
    sock.settimeout(20)
    print("stop:", r.recv_packet())

    g = r.regs()
    print(f"@BP1 RIP=0x{g['RIP']:x}  RSI=0x{g['RSI']:x}  RDI=0x{g['RDI']:x}  RCX=0x{g['RCX']:x}")
    mem = r.read_mem(VAR_CHUNK, 8)
    print(f"[chunk_len]=0x{int.from_bytes(mem[0:4],'little'):x}  [copied]=0x{int.from_bytes(mem[4:8],'little'):x}")

    r.cmd("z1,%x,1" % BP_EDI)                       # remove BP1
    print("step mov edi :", r.cmd("s"))
    g = r.regs()
    print(f"  RDI now = 0x{g['RDI']:x}   (expect 0x100000)")
    print("step add edi :", r.cmd("s"))
    g = r.regs()
    print(f"  RDI now = 0x{g['RDI']:x}   (expect 0x100000)")
    print("step mov ecx :", r.cmd("s"))
    g = r.regs()
    print(f"  RCX now = 0x{g['RCX']:x}")
    print("step shr ecx :", r.cmd("s"))
    g = r.regs()
    print(f"  RCX now = 0x{g['RCX']:x}   (expect 0x3047)")
    print("step cld     :", r.cmd("s"))

    print(f"breakpoint Z1 at 0x%x (rep movsd):" % BP_REP, r.cmd(f"Z1,{BP_REP:x},1"))
    r.cmd("s")                                       # step to rep movsd
    g = r.regs()
    print(f"@BP2 RIP=0x{g['RIP']:x}  RSI=0x{g['RSI']:x}  RDI=0x{g['RDI']:x}  RCX=0x{g['RCX']:x}")
    r.cmd("z1,%x,1" % BP_REP)
    print("exec rep movsd:", r.cmd("s"))
    g = r.regs()
    print(f"after REP RIP=0x{g['RIP']:x}  RSI=0x{g['RSI']:x}  RDI=0x{g['RDI']:x}  RCX=0x{g['RCX']:x}")

    kb = r.read_mem(0x10000, 8)
    kp = r.read_mem(0x100000, 8)
    kf = r.read_mem(0xFE60, 8)
    print("mem 0x10000 :", kb.hex(" ") if kb else "read error")
    print("mem 0x100000:", kp.hex(" ") if kp else "read error")
    print("mem 0xFE60  :", kf.hex(" ") if kf else "read error")

    kb = r.read_mem(0x10000, 8)
    kp = r.read_mem(0x100000, 8)
    kf = r.read_mem(0xFE60, 8)
    print("mem 0x10000 :", kb.hex(" ") if kb else "read error")
    print("mem 0x100000:", kp.hex(" ") if kp else "read error")
    print("mem 0xFE60  :", kf.hex(" ") if kf else "read error")

    sock.close()
    proc.terminate()
    try:
        proc.wait(timeout=5)
    except subprocess.TimeoutExpired:
        proc.kill()


if __name__ == "__main__":
    main()
