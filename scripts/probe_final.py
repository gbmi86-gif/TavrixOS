#!/usr/bin/env python3
"""Final probe: (a) sanity-check that TCG write watchpoints work at all
in this QEMU build, (b) stop EXACTLY after `rep movsd` completes and
read the destination through HMP xp (raw physical) and gdb m (linear),
(c) dump the in-RAM copy-loop bytes vs the on-disk stage2 image.

Usage: python3 scripts/probe_final.py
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
STACK_PROBE = 0x7CFE          # pushed/popped by every putc_serial call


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


class Mon:
    def __init__(self):
        for _ in range(50):
            try:
                self.s = socket.create_connection(("127.0.0.1", MONPORT), timeout=1)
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
         "-serial", "file:build/s_final.log", "-display", "none",
         "-no-reboot", "-S", "-gdb", f"tcp::{GDBPORT}",
         "-monitor", f"tcp:127.0.0.1:{MONPORT},server,nowait"],
        env=dict(os.environ, LD_LIBRARY_PATH=LIBS),
        stdout=subprocess.DEVNULL, stderr=subprocess.STDOUT)
    time.sleep(1)

    r = connect()
    r.cmd("qSupported:")
    mon = Mon()

    # --- (a) watchpoint sanity: stack writes by putc_serial during boot
    print("sanity Z2 @0x%x:" % STACK_PROBE, r.cmd(f"Z2,{STACK_PROBE:x},4"))
    r.send_packet("c")
    r.s.settimeout(5)
    try:
        stop = r.recv_packet()
        print("watchpoint SANITY OK, fired:", stop[:60])
    except socket.timeout:
        print("watchpoint SANITY FAILED: stack write watch never fired")
        r.s.settimeout(3)
        r.s.sendall(b"\x03")
        try:
            r.recv_packet()
        except Exception:
            pass
    r.cmd(f"z2,{STACK_PROBE:x},4")

    # --- (b) stop at rep, then exactly after rep
    print("Z1@rep:", r.cmd(f"Z1,{BP_REP:x},1"))
    r.send_packet("c")
    r.s.settimeout(20)
    print("stop@rep:", r.recv_packet())
    g = r.regs()
    print(f"  RSI=0x{g['RSI']:x} RDI=0x{g['RDI']:x} RCX=0x{g['RCX']:x}")
    r.cmd(f"z1,{BP_REP:x},1")                     # REMOVE bp at rep
    print("Z1@after:", r.cmd(f"Z1,{BP_AFTER:x},1"))
    r.send_packet("c")                            # rep now runs to completion
    r.s.settimeout(20)
    print("stop@after:", r.recv_packet())
    g = r.regs()
    print(f"  RSI=0x{g['RSI']:x} RDI=0x{g['RDI']:x} RCX=0x{g['RCX']:x}")
    r.cmd(f"z1,{BP_AFTER:x},1")

    print("=== reads right after the rep ===")
    d = mon.send("xp /8bx 0x100000")
    print("xp phys 0x100000:", d.splitlines()[-2])
    d = mon.send("xp /8bx 0x10000")
    print("xp phys 0x10000 :", d.splitlines()[-2])
    print("gdb m 0x100000 :", r.mem(0x100000, 8).hex(" ") if r.mem(0x100000, 8) else "err")
    print("gdb m 0x10000  :", r.mem(0x10000, 8).hex(" ") if r.mem(0x10000, 8) else "err")

    # --- (c) code bytes in RAM vs on disk
    ram = r.mem(BP_REP, 6)
    disk = open("build/asm/stage2.bin", "rb").read()[BP_REP - 0x7E00:BP_REP - 0x7E00 + 6]
    print(f"code @0x{BP_REP:x} in RAM : {ram.hex(' ') if ram else 'err'}")
    print(f"code @0x{BP_REP:x} on disk: {disk.hex(' ')}")
    print("serial:", open("build/s_final.log").read() if os.path.exists("build/s_final.log") else "(none)")

    r.s.close()
    proc.terminate()
    try:
        proc.wait(timeout=5)
    except subprocess.TimeoutExpired:
        proc.kill()


if __name__ == "__main__":
    main()
