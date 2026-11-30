#!/usr/bin/env python3
"""Live CPU state inspection for the TavrixOS kernel handoff bug.

Boots build/tavrix.img in QEMU with an HMP unix monitor, waits for the
boot chain to settle (it idles after the 'L' trace), then dumps:
  - guest registers (RIP tells us WHERE the CPU actually is),
  - disassembly at RIP,
  - the kernel image bytes at phys 0x100000 (compare kernel.bin head),
  - the live PML4/PDPT/PD entries behind the -2GiB window,
  - a fetch attempt at the linear kernel entry 0xFFFFFFFF80100000.

Usage: python3 scripts/qmon_handoff.py   (run from the TavrixOS root)
"""
import os
import socket
import subprocess
import sys
import time

QEMU = "/home/z/opt/root/usr/bin/qemu-system-x86_64"
LIBS = "/home/z/opt/root/usr/lib/x86_64-linux-gnu"
MON = "/tmp/tavrix-qmon.sock"
SERIAL = "build/s_handoff.log"

CMD = [
    QEMU,
    "-L", "/home/z/opt/root/usr/share/seabios",
    "-L", "/home/z/opt/root/usr/share/qemu",
    "-nic", "none", "-m", "512",
    "-drive", "file=build/tavrix.img,format=raw",
    "-serial", f"file:{SERIAL}",
    "-display", "none", "-no-reboot",
    "-monitor", f"unix:{MON},server,nowait",
]


def main():
    if os.path.exists(MON):
        os.unlink(MON)
    proc = subprocess.Popen(CMD, env=dict(os.environ, LD_LIBRARY_PATH=LIBS),
                            stdout=subprocess.DEVNULL, stderr=subprocess.STDOUT)
    time.sleep(6)                      # boot chain settles in ~1-2 s; wait generously
    s = socket.socket(socket.AF_UNIX)
    s.connect(MON)
    s.settimeout(2.0)

    def drain():
        out = b""
        try:
            while True:
                chunk = s.recv(65536)
                if not chunk:
                    break
                out += chunk
        except socket.timeout:
            pass
        return out.decode(errors="replace")

    def send(cmd):
        s.sendall((cmd + "\n").encode())
        time.sleep(0.4)
        return drain()

    print("=== serial log ===")
    print(open(SERIAL).read() if os.path.exists(SERIAL) else "(no serial log)")

    print("=== info registers ===")
    regs = send("info registers")
    print(regs)

    rip = None
    for line in regs.splitlines():
        if line.startswith("RIP="):
            rip = line.split()[0].split("=", 1)[1]
    if rip:
        print(f"=== instructions at RIP 0x{rip} ===")
        print(send(f"x/10i 0x{rip}"))

    print("=== kernel image head at phys 0x100000 (expect fa 66 ba f8 03 b0 4b ee) ===")
    print(send("xp /16bx 0x100000"))

    print("=== PML4[0] (low identity) ===")
    print(send("xp /2gx 0x1000"))
    print("=== PML4[511] (kernel window) ===")
    print(send("xp /2gx 0x1ff8"))
    print("=== PDPT_LOW[0] ===")
    print(send("xp /2gx 0x3000"))
    print("=== PDPT_HIGH[510] ===")
    print(send("xp /2gx 0x2ff0"))
    print("=== PD_HIGH[0..3] ===")
    print(send("xp /4gx 0x4000"))

    print("=== fetch at linear kernel entry 0xFFFFFFFF80100000 ===")
    print(send("x/8i 0xFFFFFFFF80100000"))

    s.close()
    proc.terminate()
    try:
        proc.wait(timeout=5)
    except subprocess.TimeoutExpired:
        proc.kill()


if __name__ == "__main__":
    sys.exit(main())
