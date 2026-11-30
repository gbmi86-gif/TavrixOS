#!/usr/bin/env python3
"""Boot TavrixOS with an e1000 NIC, type `drivers`, save a screenshot
and check the driver framework log lines."""
import socket, subprocess, sys, time

QEMU = "/home/z/opt/root/usr/bin/qemu-system-x86_64"
LOG = "/tmp/net_demo.log"
SHOT = "/tmp/netshot.ppm"
QMP = "/tmp/netdemo.qmp"

def qmp_cmd(sock, cmd):
    sock.sendall((cmd + "\n").encode())
    time.sleep(0.3)
    try:
        return sock.recv(65536).decode(errors="replace")
    except socket.timeout:
        return ""

subprocess.run(["python3", "scripts/mkimage.py", "build"],
               capture_output=True)
sub = subprocess.Popen([
    QEMU, "-L", "/home/z/opt/root/usr/share/seabios", "-L",
    "/home/z/opt/root/usr/share/qemu", "-machine", "accel=tcg",
    "-nic", "user,model=e1000", "-m", "512", "-smp", "1",
    "-drive", "file=build/tavrix.img,format=raw",
    "-serial", "file:" + LOG, "-display", "none", "-no-reboot",
    "-qmp", "unix:" + QMP + ",server,nowait",
    "-monitor", "none"], stdout=subprocess.DEVNULL)
try:
    for _ in range(240):
        if subprocess.run(["grep", "-q", "waiting on interrupts", LOG],
                          capture_output=True).returncode == 0:
            break
        time.sleep(0.5)
    time.sleep(2.0)
    s = socket.socket(socket.AF_UNIX)
    s.connect(QMP)
    s.settimeout(2)
    qmp_cmd(s, '{"execute":"qmp_capabilities"}')
    qmp_cmd(s, '{"execute":"screendump","arguments":{"filename":"%s"}}' % SHOT)
    # type `drivers` through the serial-backed console via QMP sendkey? we
    # use the monitor-less path: sendkey per char
    for ch in "drivers\n":
        key = {" ": "spc", "\n": "ret"}.get(ch, ch)
        qmp_cmd(s, '{"execute":"send-key","arguments":'
                   '{"keys":[{"type":"qcode","data":"%s"}]}}' % key)
    time.sleep(2.5)
    qmp_cmd(s, '{"execute":"screendump","arguments":{"filename":"%s"}}' % SHOT)
    s.close()
finally:
    try:
        sub.kill()
    except Exception:
        pass

from PIL import Image
Image.open(SHOT).convert("RGB").save(
    "docs/screenshots/drivers-tree.png", optimize=True)

log = open(LOG, errors="replace").read()
ok = ("e1000: ctrl" in log and "mac 52:54:00" in log and "link up" in log)
print("NET DEMO:", "OK - e1000 attached (MAC + link up), "
      "screenshot docs/screenshots/drivers-tree.png" if ok else "FAIL")
sys.exit(0 if ok else 1)
