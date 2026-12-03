#!/bin/bash
# TavrixOS canonical run (v2.1): 2 vCPUs + an AHCI scratch disk.
#
# The AHCI disk is a fresh copy of the boot disk so the storage selftest
# can compare the e1000-style ATA PIO path against the AHCI DMA path over
# the SAME LBAs. TDF/TFSD keep living on the default device (ata0); the
# AHCI disk registers as a second block device only.
#
# Usage examples:
#   scripts/run.sh -serial file:/tmp/tavrix.log -display none -no-reboot
#   scripts/run.sh -serial stdio -display sdl
set -e
cd "$(dirname "$0")/.."

[ -f build/tavrix.img ] || {
    echo "no build/tavrix.img - run scripts/build_direct.sh first" >&2
    exit 1
}
cp -f build/tavrix.img build/scratch.img

Q=qemu-system-x86_64
command -v $Q >/dev/null 2>&1 || Q=/home/z/opt/root/usr/bin/qemu-system-x86_64

FLAGS=()
[ -d /home/z/opt/root/usr/share/qemu ] && \
    FLAGS+=(-L /home/z/opt/root/usr/share/qemu -L /home/z/opt/root/usr/share/seabios)

exec $Q "${FLAGS[@]}" -smp 2 -m 512 \
    -drive file=build/tavrix.img,format=raw \
    -device ich9-ahci,id=ahci0 \
    -drive file=build/scratch.img,format=raw,if=none,id=ahdisk \
    -device ide-hd,drive=ahdisk,bus=ahci0.0 \
    "$@"
