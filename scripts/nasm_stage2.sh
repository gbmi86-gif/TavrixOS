#!/bin/bash
# assemble boot/stage2.asm with KERNEL_SIZE baked in from the built kernel.bin
# usage: nasm_stage2.sh <nasm> <stage2.asm> <kernel.bin> <out>
set -e
NASM="$1"; SRC="$2"; KERNEL="$3"; OUT="$4"
SIZE=$(stat -c %s "$KERNEL")
"$NASM" -f bin "-DKERNEL_SIZE=$SIZE" "$SRC" -o "$OUT"
echo "stage2.bin assembled (kernel image: $SIZE bytes)"
