# TavrixOS - modular x86-64 kernel (C + NASM), built with the *system* gcc
# directly (no x86_64-elf-gcc cross toolchain required).
cmake_minimum_required(VERSION 3.16)

project(TavrixOS C ASM_NASM)

# nasm does not create intermediate directories: the flat boot binaries go
# to ${CMAKE_BINARY_DIR}/asm, so create it up front (clean builds) and guard
# every custom command that writes into it (idempotent, survives rm -rf).
file(MAKE_DIRECTORY ${CMAKE_BINARY_DIR}/asm)

set(CMAKE_ASM_NASM_OBJECT_FORMAT elf64)

if(NOT CMAKE_BUILD_TYPE)
    set(CMAKE_BUILD_TYPE Release)
endif()

set(TAVRIX_C_FLAGS
    -ffreestanding
    -fno-stack-protector
    -fno-pic
    -fno-pie
    -mno-red-zone
    -mno-mmx
    -mno-sse
    -mno-sse2
    -mno-80387
    -mcmodel=kernel
    -fno-builtin
    -Wall
    -Wextra
    -Werror
    -O2
)

set(TAVRIX_LINK_FLAGS
    -nostdlib
    -no-pie
    -Wl,-T,${CMAKE_SOURCE_DIR}/linker/kernel.ld
    -Wl,--build-id=none
    -Wl,-z,noexecstack
    # the flat kernel image is one RWX segment by design (it is copied
    # out of the bootloader wholesale) - keep modern binutils quiet
    -Wl,--no-warn-rwx-segments
)

set(KERNEL_SOURCES
    kernel/kernel.c
    kernel/kprintf.c
    kernel/string.c
    kernel/tests.c
    kernel/power/power.c
    kernel/power/power_callback.c
    io/io.c
    io/interrupts.c
    io/mouse.c
    fs/ata.c
    fs/tdf.c
    fs/tfsd.c
    fs/diskman.c
    drivers/drvman.c
    drivers/devmgr.c
    drivers/pci.c
    drivers/blkdev.c
    drivers/devtree.c
    drivers/ata_drv.c
    drivers/serial_drv.c
    drivers/monitor_drv.c
    drivers/net_e1000.c
    drivers/sata_ahci.c
    drivers/usb_uhci.c
    drivers/uvc_cam.c
    drivers/gpu.c
    fs/ramfs.c
    fs/store.c
    user/syscall.c
    user/uload.c
    user/exec.c
    user/lbt.c
    user/lbt_embed.h
    users/user_accounts.c
    sessions/session.c
    gui/widgets.c
    gdt/gdt.c
    idt/idt.c
    cpu/cpu.c
    memory/pmm.c
    memory/page.c
    memory/vmm.c
    memory/heap.c
    memory/slab.c
    time/time.c
    time/timer.c time/clock.c
    time/hpet.c
    time/pit.c
    scheduler/scheduler.c
    threads/threads.c
    process/process.c
    process/session.c
    crypto/crc32.c
    crypto/sha256.c
    crypto/sha512.c
    crypto/hash.c
    crypto/salt.c
    crypto/crypto.c
    crypto/ack.c
    crypto/sigverify.c
    crypto/tfsec.c
    crypto/ed25519.c
    ipc/uuid.c
    ipc/pmitc.c
    acpi/acpi.c
    apic/apic.c
    smp/smp.c
    ui/ui.c
    ui/ui_gfx.c
    ui/font.c
    video/video.c
    gem/gem.c
)

set(KERNEL_ASM_SOURCES
    arch/x86-64/entry.asm
    arch/x86-64/gdt.asm
    arch/x86-64/idt.asm
    arch/x86-64/isr.asm
    arch/x86-64/cpu.asm
    arch/x86-64/context.asm
    arch/x86-64/ap_trampoline.asm
)

find_package(Python3 COMPONENTS Interpreter REQUIRED)

add_executable(tavrix.elf ${KERNEL_SOURCES} ${KERNEL_ASM_SOURCES})

target_include_directories(tavrix.elf PRIVATE
    ${CMAKE_SOURCE_DIR}
    ${CMAKE_SOURCE_DIR}/kernel
    ${CMAKE_SOURCE_DIR}/include
)
target_compile_options(tavrix.elf PRIVATE
    $<$<COMPILE_LANGUAGE:C>:${TAVRIX_C_FLAGS}>
)
target_link_options(tavrix.elf PRIVATE ${TAVRIX_LINK_FLAGS})
set_target_properties(tavrix.elf PROPERTIES LINKER_LANGUAGE C)

# flat binary: LMAs start at 0x100000 with _start first
add_custom_command(
    OUTPUT  ${CMAKE_BINARY_DIR}/kernel.bin
    COMMAND ${CMAKE_OBJCOPY} -O binary
            $<TARGET_FILE:tavrix.elf>
            ${CMAKE_BINARY_DIR}/kernel.bin
    DEPENDS tavrix.elf
    COMMENT "objcopy -> kernel.bin"
)

# ---- boot stages (flat real-mode binaries) ----
add_custom_command(
    OUTPUT  ${CMAKE_BINARY_DIR}/asm/stage1.bin
    COMMAND ${CMAKE_COMMAND} -E make_directory ${CMAKE_BINARY_DIR}/asm
    COMMAND ${CMAKE_ASM_NASM_COMPILER} -f bin
            ${CMAKE_SOURCE_DIR}/boot/stage1.asm
            -o ${CMAKE_BINARY_DIR}/asm/stage1.bin
    DEPENDS ${CMAKE_SOURCE_DIR}/boot/stage1.asm
    COMMENT "nasm stage1.bin"
)

add_custom_command(
    OUTPUT  ${CMAKE_BINARY_DIR}/asm/stage2.bin
    COMMAND ${CMAKE_COMMAND} -E make_directory ${CMAKE_BINARY_DIR}/asm
    COMMAND bash ${CMAKE_SOURCE_DIR}/scripts/nasm_stage2.sh
            ${CMAKE_ASM_NASM_COMPILER}
            ${CMAKE_SOURCE_DIR}/boot/stage2.asm
            ${CMAKE_BINARY_DIR}/kernel.bin
            ${CMAKE_BINARY_DIR}/asm/stage2.bin
    DEPENDS ${CMAKE_SOURCE_DIR}/boot/stage2.asm ${CMAKE_SOURCE_DIR}/scripts/nasm_stage2.sh ${CMAKE_BINARY_DIR}/kernel.bin
    COMMENT "nasm stage2.bin (KERNEL_SIZE injected)"
)

add_custom_target(bootasm DEPENDS
    ${CMAKE_BINARY_DIR}/asm/stage1.bin
    ${CMAKE_BINARY_DIR}/asm/stage2.bin
)

# ---- ring-3 user programs (archive embedded at byte 48 MiB) ----
# one 1 MiB VA slot per program: 0x10000000 + i * 0x100000, kept in
# sync with scripts/mkimage.py (USER_BASE / USER_STRIDE)
set(USER_PROGS hello fsdemo sh forkdemo fddemo clockdemo pingdemo libdemo icondemo)
set(_ui 0)
foreach(p ${USER_PROGS})
    math(EXPR _ubase "0x10000000 + ${_ui} * 0x100000")
    set(BASE ${_ubase})
    configure_file(${CMAKE_SOURCE_DIR}/user/user.ld.tmpl
                   ${CMAKE_BINARY_DIR}/user_${p}.ld @ONLY)
    add_custom_command(
        OUTPUT  ${CMAKE_BINARY_DIR}/user_${p}.bin
        COMMAND gcc -c -ffreestanding -fno-stack-protector -fno-pic -fno-pie
                    -mno-red-zone -mno-mmx -mno-sse -mno-sse2 -O2
                    ${CMAKE_SOURCE_DIR}/user/${p}.c
                    -o ${CMAKE_BINARY_DIR}/${p}.u.o
        COMMAND ld -T ${CMAKE_BINARY_DIR}/user_${p}.ld -static -no-pie
                    --build-id=none -z noexecstack
                    -o ${CMAKE_BINARY_DIR}/user_${p}.elf
                    ${CMAKE_BINARY_DIR}/${p}.u.o
        COMMAND objcopy -O binary ${CMAKE_BINARY_DIR}/user_${p}.elf
                    ${CMAKE_BINARY_DIR}/user_${p}.bin
        DEPENDS ${CMAKE_SOURCE_DIR}/user/${p}.c
                ${CMAKE_SOURCE_DIR}/user/user.ld.tmpl
        COMMENT "building ring-3 user program (${p})"
    )
    list(APPEND USER_BINS ${CMAKE_BINARY_DIR}/user_${p}.bin)
    math(EXPR _ui "${_ui} + 1")
endforeach()
add_custom_target(tavrix_user DEPENDS ${USER_BINS})

# ---- 0.31.0: LBT linker book - pack libfmt.lbt and emit the
# kernel-resident header the loader validates at boot ----
set(LBT_BASE 335544320)                # 0x14000000 library district
set(BASE ${LBT_BASE})
configure_file(${CMAKE_SOURCE_DIR}/user/user.ld.tmpl
               ${CMAKE_BINARY_DIR}/libfmt.ld @ONLY)
add_custom_command(
    OUTPUT  ${CMAKE_SOURCE_DIR}/user/lbt_embed.h
    COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/scripts/mklbt.py
    DEPENDS ${CMAKE_SOURCE_DIR}/user/libfmt.c
            ${CMAKE_SOURCE_DIR}/user/libpgv.c
            ${CMAKE_SOURCE_DIR}/user/gem32.c
            ${CMAKE_SOURCE_DIR}/user/pgv32_icons.h
            ${CMAKE_SOURCE_DIR}/user/pgv_font_8x16.c
            ${CMAKE_SOURCE_DIR}/user/user.ld.tmpl
            ${CMAKE_SOURCE_DIR}/scripts/mklbt.py
    COMMENT "packing libfmt.lbt + libpgv.lbt -> user/lbt_embed.h"
)

# ---- disk + ISO images ----
add_custom_target(images ALL
    COMMAND ${Python3_EXECUTABLE} ${CMAKE_SOURCE_DIR}/scripts/mkimage.py ${CMAKE_BINARY_DIR}
    DEPENDS tavrix.elf bootasm tavrix_user
    WORKING_DIRECTORY ${CMAKE_BINARY_DIR}
    COMMENT "mkimage.py -> tavrix.img + tavrix.iso"
)

# ---- run helpers ----
add_custom_target(run
    COMMAND qemu-system-x86_64 -m 512
            -drive file=${CMAKE_BINARY_DIR}/tavrix.img,format=raw
            -serial stdio -display none -no-reboot
    DEPENDS images
    WORKING_DIRECTORY ${CMAKE_BINARY_DIR}
    COMMENT "boot tavrix.img in QEMU (serial console)"
)

add_custom_target(run-iso
    COMMAND qemu-system-x86_64 -m 512
            -cdrom ${CMAKE_BINARY_DIR}/tavrix.iso -boot d
            -serial stdio -display none -no-reboot
    DEPENDS images
    WORKING_DIRECTORY ${CMAKE_BINARY_DIR}
    COMMENT "boot tavrix.iso in QEMU (serial console)"
)
