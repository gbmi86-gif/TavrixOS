#!/usr/bin/env python3
"""Scan guest RAM for the kernel image copy via QEMU's GDB remote stub.

The boot chain dies after 'L' with the kernel entry memory all zeros,
while the KB_BUF read buffer (phys 0x10000) holds the kernel. This tool
finds WHERE the unreal-mode rep movsd actually put the bytes (or proves
no copy exists anywhere in low RAM):

  1. boots build/tavrix.img paused, with the gdb stub on 127.0.0.1:1234
  2. continues for ~6 s (the chain settles in the zero-execution loop)
  3. interrupts the CPU and reads RIP from the 'g' register packet
  4. walks phys 0..SCAN_MB MiB through the identity map with 'm' packets
  5. reports every occurrence of the kernel entry signature and whether
     it is a full kernel.bin match

Usage: python3 scripts/gdbscan.py [scan_mib]
"""
import socket
import subprocess
import sys
import time

QEMU = "/home/z/opt/root/usr/bin/qemu-system-x86_64"
LIBS = "/home/z/opt/root/usr/lib/x86_64-linux-gnu"
PORT = 1234
CHUNK = 1024                      # bytes per 'm' read (fits the RSP packet)
SCAN_MB = float(sys.argv[1]) if len(sys.argv) > 1 else 8.0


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
            # strip acks, find $...#
            while buf.startswith(b"+") or buf.startswith(b"-"):
                buf = buf[1:]
            i = buf.find(b"$")
            j = buf.find(b"#", i)
            if i >= 0 and j >= 0 and j + 2 < len(buf):
                self.s.sendall(b"+")            # ack
                return buf[i + 1:j].decode()

    def cmd(self, data):
        self.send_packet(data)
        return self.recv_packet()

    def read_mem(self, addr, size):
        out = bytearray()
        while size > 0:
            n = min(size, CHUNK)
            r = self.cmd(f"m{addr:x},{n:x}")
            if r.startswith("E"):
                raise RuntimeError(f"read at 0x{addr:x}: {r}")
            out += bytes.fromhex(r)
            addr += n
            size -= n
        return bytes(out)


def main():
    proc = subprocess.Popen(
        [QEMU, "-L", "/home/z/opt/root/usr/share/seabios",
         "-L", "/home/z/opt/root/usr/share/qemu", "-nic", "none",
         "-m", "512", "-drive", "file=build/tavrix.img,format=raw",
         "-serial", "file:build/s_gdbscan.log", "-display", "none",
         "-no-reboot", "-S", "-gdb", f"tcp::{PORT}"],
        env=dict(os.environ, LD_LIBRARY_PATH=LIBS),
        stdout=subprocess.DEVNULL, stderr=subprocess.STDOUT)

    for _ in range(50):
        try:
            sock = socket.create_connection(("127.0.0.1", PORT), timeout=1)
            break
        except OSError:
            time.sleep(0.1)
    else:
        raise SystemExit("could not connect to gdb stub")

    r = Rsp(sock)
    r.cmd("qSupported:")
    r.send_packet("c")              # resume; the reply only arrives on interrupt
    time.sleep(6)
    sock.sendall(b"\x03")           # Ctrl-C: stop the CPU
    stop = r.recv_packet()
    print("stop reply:", stop)

    regs = r.cmd("g")
    try:
        rip = int.from_bytes(bytes.fromhex(regs[128:144]), "little")
        rax = int.from_bytes(bytes.fromhex(regs[0:16]), "little")
        print(f"RIP=0x{rip:x}  RAX=0x{rax:x}")
    except Exception as e:
        print("register parse failed:", e)

    kernel = open("build/kernel.bin", "rb").read()
    sig = kernel[:8]
    total = int(SCAN_MB * 1024 * 1024)
    print(f"scanning phys 0x0..0x{total:x} for kernel signature...")
    mem = r.read_mem(0, total)

    hits = 0
    off = 0
    while True:
        i = mem.find(sig, off)
        if i < 0:
            break
        full = mem[i:i + len(kernel)] == kernel
        print(f"signature at phys 0x{i:x}  full-copy-match={full}")
        hits += 1
        off = i + 1
    print(f"{hits} signature hit(s); kernel.bin = {len(kernel)} bytes")
    print("KB_BUF head:", mem[0x10000:0x10008].hex(" "))
    print("KERNEL_PHYS head:", mem[0x100000:0x100008].hex(" "))

    sock.close()
    proc.terminate()
    try:
        proc.wait(timeout=5)
    except subprocess.TimeoutExpired:
        proc.kill()


if __name__ == "__main__":
    import os
    main()
