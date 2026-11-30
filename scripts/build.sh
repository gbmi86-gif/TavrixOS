#!/bin/bash
# TavrixOS build helper: configure + build + (optionally) run in QEMU.
# Uses the system gcc directly (no x86_64-elf cross compiler needed).
set -e
cd "$(dirname "$0")/.."

# sandbox convenience: local nasm/cmake, if present
[ -d /home/z/opt/root/usr/bin ] && export PATH="/home/z/opt/root/usr/bin:$PATH"

MODE="${1:-build}"          # build | run | run-iso | clean

case "$MODE" in
clean)
    rm -rf build
    exit 0
    ;;
esac

cmake -DCMAKE_TOOLCHAIN_FILE=cmake/toolchain-x86_64.cmake -B build
cmake --build build -j "$(nproc 2>/dev/null || echo 2)"

case "$MODE" in
run)
    echo "--- booting tavrix.img (Ctrl-C to quit) ---"
    exec qemu-system-x86_64 -m 512 \
        -drive file=build/tavrix.img,format=raw \
        -serial stdio -display none -no-reboot
    ;;
run-iso)
    echo "--- booting tavrix.iso (Ctrl-C to quit) ---"
    exec qemu-system-x86_64 -m 512 \
        -cdrom build/tavrix.iso -boot d \
        -serial stdio -display none -no-reboot
    ;;
esac
