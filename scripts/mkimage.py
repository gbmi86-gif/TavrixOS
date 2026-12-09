#!/usr/bin/env python3
"""TavrixOS image builder.
Inputs:  build/asm/stage1.bin (512B), build/asm/stage2.bin (4096B),
         build/kernel.bin (flat higher-half image)
Outputs: tavrix.img  - raw HDD image (stage1 MBR + stage2, kernel at 32 MiB)
         tavrix.iso  - bootable ISO9660 (El Torito, no-emulation) generated
                       from scratch so LBAs are fully deterministic:
                         LBA 16 PVD, 17 boot record, 18 terminator,
                         19 boot catalog, 20/21 path tables, 22 root dir,
                         24 loader.bin (stage1+stage2), 16384 kernel.bin
Both images place the kernel at byte offset 32 MiB (LBA 0x10000 on 512-byte
media), which stage2.asm resolves against the live BIOS block size
(512 hdd / 2048 cd). Every LBA below 0x10000 stays inside the reserved
bootloader/BIOS zone, so the kernel image can never overlap boot
structures on either media.
"""
import sys, os, struct, zlib
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import tdf_tool                              # TDF v0.1 encoder (shared)
import tfss_build                            # TFSS volume builder
import sign_userarc

STAGE1 = "asm/stage1.bin"
STAGE2 = "asm/stage2.bin"
KERNEL = "kernel.bin"
IMG_OUT = "tavrix.img"
ISO_OUT = "tavrix.iso"

BLOCK = 2048
KERNEL_BYTE_OFFSET = 0x2000000            # 32 MiB = LBA 0x10000 (512B media)
IMG_TOTAL_SIZE = 64 * 1024 * 1024         # disc size BIOS-visible past kernel end
ISO_LOADER_LBA = 24
ISO_KERNEL_LBA = KERNEL_BYTE_OFFSET // BLOCK  # 16384 (2048B blocks)
USER_BYTE_OFFSET = 0x3000000              # 48 MiB = ATA LBA 0x18000 (512B)
ISO_USER_LBA = USER_BYTE_OFFSET // BLOCK  # 24576 (2048B blocks)
USER_PROGS    = ["hello", "fsdemo", "sh", "forkdemo", "fddemo", "clockdemo", "pingdemo", "libdemo", "icondemo"]       # ring-3 programs (build order)
USER_BASE     = 0x10000000                # first program VA slot
USER_STRIDE   = 0x100000                  # 1 MiB per program
DATE = bytes([0x7E, 0x0B, 0x1B, 0x00, 0x00, 0x00, 0x00])  # 2026-11-27, ISO 7-byte field
# --- HDD layout: TDF v0.1 + ONE system partition ("drive C") ---------------
#   LBA 0            stage1 (BIOS boot sector)
#   LBA 1            TDF primary header, LBA 2..129 primary directory
#   LBA 130..137     stage2 (4 KiB)        - bootloader zone, no partition
#   LBA 138..2047    reserved for future bootloader modules
#   LBA 2048..       TSP = the TFSS system volume (kernel + user archive are
#                    files inside it); the rest of the disk is free for
#                    data partitions the user creates later
#   last 129 LBAs    backup directory + backup header
STAGE2_LBA_HDD = 130
TSP_FIRST, TSP_SECT = 2048, 61440            # 30 MiB (allocator cap)
USERFILE_SECTORS = 64 + 8 + 1                # archive + TFSC + TVSG

def pad(b, size):
    assert len(b) <= size, f"image part {len(b)} > {size} bytes"
    return b + b"\x00" * (size - len(b))

def elf_memsz(path):
    """memory image size (payload + bss) from the ELF program headers:
    max(vaddr + memsz) over PT_LOAD, minus the link base. The flat .bin
    carries no bss - without this the loader under-maps programs whose
    static buffers cross the last payload page."""
    import struct as _s
    with open(path, "rb") as f:
        d = f.read()
    if d[:4] != b"\x7fELF" or len(d) < 0x40:
        return 0
    phoff = _s.unpack_from("<Q", d, 0x20)[0]
    phentsize, phnum = _s.unpack_from("<HH", d, 0x36)
    lo, hi = None, 0
    for i in range(phnum):
        off = phoff + i * phentsize
        if off + 56 > len(d):
            break
        if _s.unpack_from("<I", d, off)[0] != 1:   # PT_LOAD
            continue
        vaddr = _s.unpack_from("<Q", d, off + 16)[0]
        memsz = _s.unpack_from("<Q", d, off + 40)[0]
        if memsz == 0:          # the linker emits empty phantom LOADs
            continue            # with vaddr 0 - they would zero the base
        lo = vaddr if lo is None else min(lo, vaddr)
        hi = max(hi, vaddr + memsz)
    return hi - lo if lo is not None else 0

def build_user_blob(prog_bins):
    """user archive v2 (magic TVRA): header sector + directory sector +
    concatenated flat payloads. One 1 MiB VA slot per program, entry VA
    stored in the directory (mirrored by user/uload.c)."""
    hdr = struct.pack("<IIII", 0x41525654, 2, len(prog_bins), 0)
    ents, payload, off = b"", b"", 2      # dir at sector 1, payload at 2
    for name, data, memsz in prog_bins:
        assert 0 < len(data) <= 31 * 512, f"user program {name} too big"
        assert memsz >= len(data), f"{name}: memsz smaller than payload"
        entry = USER_BASE + len(ents) // 36 * USER_STRIDE
        ents += name.encode().ljust(16, b"\x00")[:16]
        ents += struct.pack("<I", len(data))
        ents += struct.pack("<Q", entry)
        ents += struct.pack("<II", off, memsz)
        payload += data + b"\x00" * ((-len(data)) % 512)
        off += (len(data) + 511) // 512
    ents += b"\x00" * ((-len(ents)) % 512)
    blob = hdr.ljust(512, b"\x00") + ents + payload
    assert len(blob) <= 64 * 512, "user archive exceeds 64 sectors"
    return blob

def build_userfile(user_blob):
    """operation/system/userarc.bin: 64-sector archive, 8-sector TFSC
    table, 1-sector TVSG record (sign_userarc is the single source of the
    record formats; the kernel reads them at these sector offsets)."""
    archive = bytes(user_blob[:sign_userarc.ARCHIVE_LEN]).ljust(
        sign_userarc.ARCHIVE_LEN, b"\x00")
    tfsc = sign_userarc.tfsc_table(archive)
    assert len(tfsc) == 4096
    sig = sign_userarc.sig_record(archive)
    return archive + tfsc + sig


def build_img(stage1, stage2, kernel, user_blob):
    total = IMG_TOTAL_SIZE // 512
    table = tdf_tool.build_table(total, [
        ("TSP", TSP_FIRST, TSP_FIRST + TSP_SECT - 1, "TFSS",
         tdf_tool.ATTR_SYSTEM | tdf_tool.ATTR_BOOTABLE),
    ])
    volume = tfss_build.build_system_volume(
        TSP_SECT // tfss_build.SPB, kernel, build_userfile(user_blob))
    img = bytearray(IMG_TOTAL_SIZE)

    def put(lba, data):
        o = lba * 512
        assert o + len(data) <= len(img), "write past the image end"
        img[o:o + len(data)] = data

    put(0, stage1)
    put(table["primary_header_lba"], table["header"])
    put(table["primary_directory_lba"], table["directory"])
    put(STAGE2_LBA_HDD, pad(stage2, 4096))
    put(TSP_FIRST, volume)
    put(table["backup_directory_lba"], table["directory"])
    put(table["backup_header_lba"], table["header"])
    return bytes(img)

def dir_record(name, lba, size, flags=0):
    rec = bytearray()
    rec.append(0)                              # filled later (length)
    rec.append(0)                              # extended attr length
    rec += struct.pack("<II", lba, lba)        # LBA both-endian
    rec += struct.pack("<II", size, size)      # size both-endian
    rec += DATE
    rec.append(flags)                          # file flags
    rec.append(0)                              # file unit size
    rec.append(0)                              # interleave gap
    rec += struct.pack("<HH", 1, 1)            # volume sequence
    rec.append(len(name))                      # name length (pad to even)
    rec += name
    if len(name) % 2 == 0:
        rec.append(0)
    rec[0] = len(rec)
    return bytes(rec)

def a_chars(s, n):
    return s.upper().ljust(n)[:n].encode("ascii")

def both16(v):
    return struct.pack("<HH", v, v)

def both32(v):
    return struct.pack("<II", v, v)

def build_iso(stage1, stage2, kernel, user_blob):
    loader = stage1 + pad(stage2, 4096)
    loader_lba, loader_sz = ISO_LOADER_LBA, len(loader)
    kernel_lba, kernel_sz = ISO_KERNEL_LBA, len(kernel)
    user_lba, user_sz = ISO_USER_LBA, len(user_blob)
    total_lbas = max(kernel_lba + (kernel_sz + BLOCK - 1) // BLOCK,
                     loader_lba + (loader_sz + BLOCK - 1) // BLOCK,
                     user_lba + (user_sz + BLOCK - 1) // BLOCK)

    iso = bytearray(BLOCK * (ISO_LOADER_LBA))

    def put(lba, data):
        start = lba * BLOCK
        end = start + len(data)
        if end > len(iso):
            # zero-fill any gap explicitly: a plain slice assignment with
            # start > len() is CLAMPED by Python and would silently append
            # the data at the wrong LBA
            iso.extend(b"\x00" * (end - len(iso)))
        iso[start:end] = data

    # --- PVD (LBA 16) ---
    pvd = bytearray(BLOCK)
    pvd[0] = 1
    pvd[1:6] = b"CD001"
    pvd[6] = 1
    pvd[8:40] = a_chars("TAVRIXOS", 32)              # system id
    pvd[40:72] = a_chars("TAVRIXOS_BOOT", 32)        # volume id
    pvd[80:84] = both32(total_lbas)                  # volume space size
    pvd[120:122] = both16(1)                         # volume set size
    pvd[124:126] = both16(1)                         # sequence
    pvd[128:132] = both16(BLOCK)                     # logical block size
    pvd[132:140] = both32(0)                         # path table size (fix up)
    pvd[140:144] = struct.pack("<I", 20)             # L-path table lba
    pvd[144:148] = struct.pack("<I", 0)              # opt L (none)
    pvd[148:152] = struct.pack(">I", 21)             # M-path table lba
    pvd[152:156] = struct.pack(">I", 0)
    root = dir_record(b"\x00", 22, BLOCK, flags=2)   # root dir record
    root = bytes([34]) + root[1:]                    # record length 34
    pvd[156:190] = root
    pvd[190:318] = a_chars("TAVRIXOS", 128)[:128]    # volume set id
    pvd[318:446] = a_chars("TAVRIX PROJECT", 128)[:128]
    pvd[813:813 + 32] = b"TAVRIXOS BOOTABLE ISO"
    put(16, bytes(pvd))

    # --- Boot Record Volume Descriptor (LBA 17) ---
    brvd = bytearray(BLOCK)
    brvd[0] = 0
    brvd[1:6] = b"CD001"
    brvd[6] = 1
    # NUL-padding after the 23-char identifier is mandatory: SeaBIOS
    # validates this field with strcmp (not memcmp), so a space-padded
    # field fails the signature check with "code 0005"
    brvd[7:30] = b"EL TORITO SPECIFICATION"
    brvd[71:75] = struct.pack("<I", 19)              # catalog at LBA 19
    put(17, bytes(brvd))

    # --- Terminator (LBA 18) ---
    term = bytearray(BLOCK)
    term[0] = 0xFF
    term[1:6] = b"CD001"
    term[6] = 1
    put(18, bytes(term))

    # --- Boot catalog (LBA 19) ---
    cat = bytearray(BLOCK)
    val = bytearray(32)
    val[0] = 0x01                                    # header id
    val[1] = 0x00                                    # platform x86
    for i, ch in enumerate(b"TAVRIXOS"):             # id string (24 bytes)
        val[7 + i] = ch
    val[30] = 0x55
    val[31] = 0xAA
    words = struct.unpack("<16H", bytes(val))
    csum = (-sum(words)) & 0xFFFF
    val[28:30] = struct.pack("<H", csum)
    cat[0:32] = val
    dflt = bytearray(32)
    dflt[0] = 0x88                                   # bootable
    dflt[1] = 0x00                                   # no emulation
    dflt[2:4] = struct.pack("<H", 0x07C0)            # load segment 0x7C00
    dflt[4] = 0                                      # system type
    loader_sectors = (len(loader) + 511) // 512      # virtual 512B sectors
    dflt[6:8] = struct.pack("<H", loader_sectors)
    dflt[8:12] = struct.pack("<I", loader_lba)       # load RBA
    cat[32:64] = dflt
    put(19, bytes(cat))

    # --- path tables (LBA 20 LE, 21 BE) ---
    pt = bytearray()
    pt += bytes([1])                                 # root dir number
    pt += a_chars("", 8)                             # directory id (root)
    pt += struct.pack("<H", 1)                       # parent number
    pt += struct.pack("<I", 22)                      # root dir lba
    pt_le = pt + b"\x00" * (BLOCK - len(pt))
    pt_be = bytearray(pt_le)
    pt_be[8:12] = struct.pack(">I", 22)
    put(20, bytes(pt_le))
    put(21, bytes(pt_be))

    # --- root directory (LBA 22) ---
    rd = bytearray()
    rd += dir_record(b"\x00", 22, BLOCK, flags=2)    # self
    rd += dir_record(b"\x01", 22, BLOCK, flags=2)    # parent
    rd += dir_record(b"LOADER.;1", loader_lba, loader_sz)
    rd += dir_record(b"KERNEL.;1", kernel_lba, kernel_sz)
    put(22, pad(bytes(rd), BLOCK))

    # --- files ---
    put(loader_lba, pad(loader, BLOCK * ((loader_sz + BLOCK - 1) // BLOCK)))
    kblocks = (kernel_sz + BLOCK - 1) // BLOCK
    put(kernel_lba, pad(kernel, BLOCK * kblocks))
    put(user_lba, pad(user_blob, BLOCK * ((user_sz + BLOCK - 1) // BLOCK)))

    return bytes(iso[: (max(total_lbas, kernel_lba + kblocks)) * BLOCK])

def main():
    # base dir = build directory (passed by CMake, defaults to cwd)
    base = sys.argv[1] if len(sys.argv) > 1 else "."
    with open(os.path.join(base, STAGE1), "rb") as f: stage1 = f.read()
    with open(os.path.join(base, STAGE2), "rb") as f: stage2 = f.read()
    with open(os.path.join(base, KERNEL), "rb") as f: kernel = f.read()
    assert len(stage1) == 512, "stage1 must be 512 bytes"
    assert len(kernel) > 0

    prog_bins = []
    for name in USER_PROGS:
        with open(os.path.join(base, f"user_{name}.bin"), "rb") as f:
            data = f.read()
        prog_bins.append((name, data,
                          elf_memsz(os.path.join(base, f"user_{name}.elf"))))
    user_blob = build_user_blob(prog_bins)
    img = build_img(stage1, stage2, kernel, user_blob)
    import sign_userarc                      # 0.22.0: ed25519 TVSG record
    img = bytearray(img)
    # (the HDD image carries the signature records INSIDE userarc.bin)
    img = bytes(img)
    with open(os.path.join(base, IMG_OUT), "wb") as f:
        f.write(img)
    print(f"wrote {IMG_OUT}: {len(img)} bytes "
          f"(TDF v0.1: stage2@{STAGE2_LBA_HDD}, system partition TFSS@"
          f"{TSP_FIRST} holding kernel ({len(kernel)} bytes) + userarc, "
          f"userarc signed ed25519 TVSG + TFSC)")

    iso = build_iso(stage1, stage2, kernel, user_blob)
    iso = bytearray(iso)
    sign_userarc.stamp_bytes(iso)
    sign_userarc.stamp_tfsc_bytes(iso)
    iso = bytes(iso)
    with open(os.path.join(base, ISO_OUT), "wb") as f:
        f.write(iso)
    print(f"wrote {ISO_OUT}: {len(iso)} bytes "
          f"(loader at LBA {ISO_LOADER_LBA}, kernel at LBA {ISO_KERNEL_LBA})")

if __name__ == "__main__":
    main()
