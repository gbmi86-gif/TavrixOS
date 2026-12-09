#!/bin/bash
# TavrixOS direct build (no cmake): replicates CMakeLists.txt exactly —
# same flags, same source list, same linker script, same objcopy step.
# usage: scripts/build_direct.sh
set -e
cd "$(dirname "$0")/.."

NASM="${NASM:-nasm}"
[ -x /home/z/opt/nasm/usr/bin/nasm ] && NASM=/home/z/opt/nasm/usr/bin/nasm

OBJ=build/obj
rm -rf "$OBJ"
mkdir -p "$OBJ/asm" build/asm

CFLAGS="-ffreestanding -fno-stack-protector -fno-pic -fno-pie \
 -mno-red-zone -mno-mmx -mno-sse -mno-sse2 -mno-80387 -mcmodel=kernel \
 -fno-builtin -Wall -Wextra -Werror -O2 -I. -Ikernel -Iinclude"

SRCS="kernel/kernel.c kernel/kprintf.c kernel/string.c kernel/tests.c
 kernel/power/power.c
 kernel/power/power_callback.c
 io/io.c io/interrupts.c io/mouse.c time/clock.c fs/ata.c fs/tdf.c fs/tfsd.c fs/diskman.c fs/ramfs.c drivers/drvman.c drivers/devmgr.c drivers/pci.c drivers/blkdev.c drivers/devtree.c drivers/ata_drv.c drivers/serial_drv.c drivers/monitor_drv.c drivers/net_e1000.c drivers/sata_ahci.c drivers/usb_uhci.c drivers/uvc_cam.c drivers/gpu.c user/syscall.c user/uload.c user/exec.c user/lbt.c users/user_accounts.c sessions/session.c gui/widgets.c fs/store.c gdt/gdt.c idt/idt.c cpu/cpu.c
 memory/pmm.c memory/page.c memory/vmm.c memory/heap.c memory/slab.c
 time/time.c time/timer.c time/hpet.c time/pit.c scheduler/scheduler.c threads/threads.c
 process/process.c process/session.c crypto/crc32.c crypto/sha256.c
 crypto/sha512.c crypto/hash.c crypto/salt.c crypto/crypto.c crypto/ack.c
 crypto/sigverify.c crypto/tfsec.c crypto/ed25519.c ipc/uuid.c ipc/pmitc.c
 acpi/acpi.c apic/apic.c smp/smp.c ui/ui.c ui/ui_gfx.c ui/font.c video/video.c gem/gem.c"

ASMS="arch/x86-64/entry.asm arch/x86-64/gdt.asm arch/x86-64/idt.asm
 arch/x86-64/isr.asm arch/x86-64/cpu.asm arch/x86-64/context.asm arch/x86-64/ap_trampoline.asm"

echo "--- linker books (.lbt) ---"
python3 scripts/mklbt.py

echo "--- compiling C sources ---"
for s in $SRCS; do
    o="$OBJ/$(echo "$s" | tr '/' '_')"
    o="${o%.c}.o"
    gcc $CFLAGS -c "$s" -o "$o"
done

echo "--- assembling x86-64 asm ---"
for a in $ASMS; do
    "$NASM" -f elf64 "$a" -o "$OBJ/asm_$(basename "$a" .asm).o"
done

echo "--- linking tavrix.elf ---"
gcc $CFLAGS -nostdlib -no-pie -Wl,--no-warn-rwx-segments -T linker/kernel.ld \
    -Wl,--build-id=none -Wl,-z,noexecstack -Wl,-Map,build/tavrix.map \
    -o build/tavrix.elf "$OBJ"/*.o

echo "--- objcopy -> kernel.bin ---"
objcopy -O binary build/tavrix.elf build/kernel.bin

echo "--- user programs (ring 3) ---"
UFLAGS="-ffreestanding -fno-stack-protector -fno-pic -fno-pie -mno-red-zone \
 -mno-mmx -mno-sse -mno-sse2 -O2"
USERPROGS="hello fsdemo sh forkdemo fddemo clockdemo pingdemo libdemo icondemo"
_ui=0
for p in $USERPROGS; do
    _base=$((0x10000000 + _ui * 0x100000))
    sed "s/@BASE@/$_base/" user/user.ld.tmpl > build/obj/user_$p.ld
    gcc -c $UFLAGS user/$p.c -o build/obj/$p.o
    ld -T build/obj/user_$p.ld -static -no-pie --build-id=none \
        -z noexecstack -o build/user_$p.elf build/obj/$p.o
    objcopy -O binary build/user_$p.elf build/user_$p.bin
    _ui=$((_ui + 1))
done

echo "--- boot stages ---"
bash scripts/nasm_stage2.sh "$NASM" boot/stage2.asm build/kernel.bin build/asm/stage2.bin
"$NASM" -f bin boot/stage1.asm -o build/asm/stage1.bin

echo "--- images ---"
python3 scripts/mkimage.py build

echo "--- build complete ---"
