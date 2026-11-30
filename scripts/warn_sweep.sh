#!/bin/bash
# scripts/warn_sweep.sh - compile EVERY kernel .c in the tree with the kernel
# flags and list all warnings (find-based so no directory can be forgotten).
cd /home/z/my-project/download/TavrixOS || exit 1
for f in $(find . -name "*.c" -not -path "./build/*" | sort); do
  gcc -c "$f" -o /dev/null \
      -ffreestanding -fno-stack-protector -fno-pic -mno-red-zone \
      -mcmodel=kernel -mno-sse -mno-mmx -mno-sse2 -fno-builtin \
      -Wall -Wextra -O2 -I. -Ikernel -Iinclude 2>&1 |
    grep -E "warning|error" | sed "s|^|$(basename $f): |"
done | sort -u
echo "=== sweep done ==="
