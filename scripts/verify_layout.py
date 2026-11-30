#!/usr/bin/env python3
"""Verify the TavrixOS disk-region layout of build/tavrix.img and
build/tavrix.iso after mkimage.py runs.

Checks:
  1. tavrix.img: boot signature at LBA 0, stage2 present at LBA 1,
     kernel bytes at LBA 0x10000 (byte 32 MiB) == build/kernel.bin,
     bootloader/BIOS zone LBA 9..0xFFFF is all zeros.
  2. tavrix.iso: PVD at LBA 16, boot catalog points at loader LBA 24,
     root dir record for KERNEL.;1 points at LBA 16384, kernel bytes
     at LBA 16384 == build/kernel.bin.

Exit code 0 = layout is consistent.
"""
import struct
import sys

IMG = "build/tavrix.img"
ISO = "build/tavrix.iso"
KERNEL = "build/kernel.bin"

KERNEL_LBA_512 = 0x10000          # 512-byte-sector LBA (HDD layout)
ISO_KERNEL_LBA = 16384            # 2048-byte-block LBA (ISO layout)
ISO_LOADER_LBA = 24

fails = []

def check(name, ok):
    print(("PASS  " if ok else "FAIL  ") + name)
    if not ok:
        fails.append(name)

with open(KERNEL, "rb") as f:
    kernel = f.read()

# ---------------- tavrix.img ----------------
with open(IMG, "rb") as f:
    img = f.read()

check("img: boot signature 0xAA55 at offset 510",
      img[510:512] == b"\x55\xaa")
check("img: stage2 code present at LBA 1 (non-zero)",
      img[512:516] != b"\x00" * 4)
check("img: kernel bytes at LBA 0x10000 match kernel.bin",
      img[KERNEL_LBA_512 * 512:KERNEL_LBA_512 * 512 + len(kernel)] == kernel)
USER_LBA_512 = 0x18000                # byte 48 MiB: ring-3 program archive
check("img: user archive magic TVRA (v2) at byte 48 MiB",
      img[USER_LBA_512 * 512:USER_LBA_512 * 512 + 4] == b"TVRA")
zone = img[9 * 512:KERNEL_LBA_512 * 512]
check("img: bootloader/BIOS zone LBA 9..0xFFFF all zero", zone == b"\x00" * len(zone))
check("img: total size is the fixed 64 MiB disc", len(img) == 64 * 1024 * 1024)
tail = img[KERNEL_LBA_512 * 512 + len(kernel):]

# ---------------- TavrixFS region (LBA 0x11000..) ----------------
# the persistent filesystem legitimately lives above the kernel: the gap
# between kernel end and the FS start must stay zero, and an already-booted
# image must carry a valid TFS1 superblock at the FS start
FS_LBA = 0x11000
gap = img[KERNEL_LBA_512 * 512 + len(kernel):FS_LBA * 512]
check("img: gap between kernel end and FS start is zero", gap == b"\x00" * len(gap))
fsb = img[FS_LBA * 512:FS_LBA * 512 + 512]
if fsb[0:4] == b"1HrL":
    check("img: TFSD superblock (signature 1HrL) at LBA 0x11000",
          fsb[4:8] == b"TFSD" and
          struct.unpack("<I", fsb[8:12])[0] == 1 and
          struct.unpack("<I", fsb[12:16])[0] == 4096)
    sb_blocks = struct.unpack("<I", fsb[16:20])[0]
    check("img: TFSD superblock covers the rest of the image",
          FS_LBA + sb_blocks * 8 == 131072)
elif fsb[0:4] == b"TFS1":
    check("img: legacy TavrixFS v2 superblock (pre-TFSD)",
          struct.unpack("<I", fsb[8:12])[0] + FS_LBA <= 131072)
else:
    check("img: FS region fresh (no superblock yet - formatted on first boot)",
          fsb == b"\x00" * 512)

# ---------------- tavrix.iso ----------------
with open(ISO, "rb") as f:
    iso = f.read()

BLOCK = 2048
pvd = iso[16 * BLOCK:17 * BLOCK]
check("iso: PVD magic CD001 at LBA 16", pvd[1:6] == b"CD001" and pvd[0] == 1)
vol_space = struct.unpack("<I", pvd[80:84])[0]
kblocks = (len(kernel) + BLOCK - 1) // BLOCK
check("iso: volume space covers the kernel region",
      vol_space >= ISO_KERNEL_LBA + kblocks)

brvd = iso[17 * BLOCK:18 * BLOCK]
catalog_lba = struct.unpack("<I", brvd[71:75])[0]
check("iso: boot record points at catalog LBA 19", catalog_lba == 19)

dflt = iso[19 * BLOCK + 32:19 * BLOCK + 64]
loader_rba = struct.unpack("<I", dflt[8:12])[0]
nsec = struct.unpack("<H", dflt[6:8])[0]
check("iso: El Torito default entry loads loader from LBA 24 (9 virtual sectors)",
      loader_rba == ISO_LOADER_LBA and nsec == (4608 + 511) // 512)

# walk the root directory records at LBA 22 for the KERNEL.;1 entry
rd = iso[22 * BLOCK:23 * BLOCK]
found_loader = found_kernel = False
off = 0
while off < BLOCK:
    rlen = rd[off]
    if rlen == 0:
        break
    name = rd[off + 33:off + 33 + rd[off + 32]]
    lba = struct.unpack("<I", rd[off + 2:off + 6])[0]
    size = struct.unpack("<I", rd[off + 10:off + 14])[0]
    if name == b"LOADER.;1":
        found_loader = (lba == ISO_LOADER_LBA and size == 4608)
    if name == b"KERNEL.;1":
        found_kernel = (lba == ISO_KERNEL_LBA and size == len(kernel))
    off += rlen
check("iso: dir record LOADER.;1 -> LBA 24, size 4608", found_loader)
check("iso: dir record KERNEL.;1 -> LBA 16384, size matches kernel.bin", found_kernel)
check("iso: kernel bytes at LBA 16384 match kernel.bin",
      iso[ISO_KERNEL_LBA * BLOCK:ISO_KERNEL_LBA * BLOCK + len(kernel)] == kernel)
gap = iso[(ISO_LOADER_LBA + 3) * BLOCK:ISO_KERNEL_LBA * BLOCK]
check("iso: gap between loader and kernel region is zero-filled",
      gap == b"\x00" * len(gap))

print()
if fails:
    print(f"{len(fails)} check(s) FAILED")
    sys.exit(1)
print("all layout checks passed")
