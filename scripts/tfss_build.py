#!/usr/bin/env python3
"""scripts/tfss_build.py - offline TFSS (fs/tfsd.c) image builder.

Builds a ready-to-mount TFSS volume so the system partition ("drive C")
ships with the kernel and the signed user archive as ordinary files:

    operation/system/kernel.bin     contiguous, named by the boot record
    operation/system/userarc.bin    archive + TFSC table + TVSG record

The on-disk format is exactly what fs/tfsd.c reads (see its geometry
block): 4 KiB blocks, superblock + mirror, 32-block journal, 8 inode-table
blocks (256 inodes x 128 B), data area from block 42. Every checksum the
kernel verifies (superblock crc32, inode crc32, file content crc32) is
produced here with zlib's IEEE CRC-32, identical to crypto/crc32.c.

Boot record (option B): 512 bytes in sector 1 of block 0 and sector 1 of
block 1 (the sectors behind the two superblocks, which TFSS never
touches), read by boot/stage2.asm:
    +0 "TBR1" +4 u32 version(1|2) +8 u32 kernel first block (FS-relative)
    +12 u32 kernel size +16 u32 CRC32C(kernel)
    v2: +20 u32 chunk size (16384) +24 u32 chunk count +28.. u32 CRC32C per chunk
    +508 u32 CRC32C(0..507)
"""
import struct
import time
import zlib

BLOCK = 4096
SPB = 8                       # 512-byte sectors per block
SB_BLOCK, SB_MIRROR_BLOCK = 0, 1
JRNL_BLOCK, JRNL_BLOCKS = 2, 32
ITBL_BLOCK, ITBL_BLOCKS = 34, 8
DATA_BLOCK = 42
INODES, INODE_SIZE = 256, 128
NDIRECT, IND_N = 12, BLOCK // 4
ROOT_INO = 1
MODE_REG, MODE_DIR = 1, 2
DIR_ENT, DIR_PER_BLK = 264, 15
TFS_MAGIC, TFS_LABEL, TFS_VERSION = b"1HrL", b"TFSD", 1


def crc32(data: bytes) -> int:
    return zlib.crc32(data) & 0xFFFFFFFF


def crc32c(data: bytes) -> int:
    """CRC-32C (Castagnoli) - same routine as tdf_tool.py / stage2.asm."""
    crc = 0xFFFFFFFF
    for b in data:
        crc ^= b
        for _ in range(8):
            crc = (crc >> 1) ^ (0x82F63B78 if crc & 1 else 0)
    return crc ^ 0xFFFFFFFF


try:                                     # fast path when tdf_tool is around
    import tdf_tool as _tdf
    crc32c = _tdf.crc32c                 # noqa: F811 (same polynomial)
except Exception:                        # pragma: no cover
    pass


class _Inode:
    def __init__(self, ino, mode):
        self.ino, self.mode = ino, mode
        self.size = 0
        self.links = 1
        self.crc = 0
        self.direct = [0] * NDIRECT
        self.indirect = 0
        self.entries = []                # dirs only: (name, ino)


class Tfss:
    def __init__(self, total_blocks: int, mtime: int | None = None):
        if total_blocks <= DATA_BLOCK + 8:
            raise ValueError("TFSS volume too small")
        self.total = total_blocks
        self.data_blocks = total_blocks - DATA_BLOCK
        self.mtime = int(time.time()) if mtime is None else mtime
        self.next_block = DATA_BLOCK     # bump allocator: contiguous runs
        self.blocks = {}                 # block number -> 4 KiB payload
        self.inodes = {}
        self._new_ino = ROOT_INO
        self.root = self._mkinode(MODE_DIR)

    # ---- allocation ----
    def _mkinode(self, mode):
        if self._new_ino >= INODES:
            raise ValueError("out of inodes")
        ino = self._new_ino
        self._new_ino += 1
        node = _Inode(ino, mode)
        self.inodes[ino] = node
        return node

    def _alloc(self, n=1) -> int:
        first = self.next_block
        if first + n > self.total:
            raise ValueError("TFSS volume full")
        self.next_block += n
        return first

    # ---- files / dirs ----
    def mkdir(self, parent: _Inode, name: str) -> _Inode:
        d = self._mkinode(MODE_DIR)
        parent.entries.append((name, d.ino))
        return d

    def add_file(self, parent: _Inode, name: str, data: bytes) -> tuple[int, int]:
        """Store `data` contiguously; returns (first data block, nblocks)."""
        nb = max(1, (len(data) + BLOCK - 1) // BLOCK) if data else 0
        if nb > NDIRECT + IND_N:
            raise ValueError("file larger than the TFSS 4 MB limit")
        f = self._mkinode(MODE_REG)
        f.size = len(data)
        f.crc = crc32(data)
        first = self._alloc(nb) if nb else 0
        for i in range(nb):
            chunk = data[i * BLOCK:(i + 1) * BLOCK]
            self.blocks[first + i] = chunk.ljust(BLOCK, b"\x00")
            if i < NDIRECT:
                f.direct[i] = first + i
        if nb > NDIRECT:
            f.indirect = self._alloc(1)          # AFTER the data run
            ind = bytearray(BLOCK)
            for i in range(NDIRECT, nb):
                struct.pack_into("<I", ind, (i - NDIRECT) * 4, first + i)
            self.blocks[f.indirect] = bytes(ind)
        parent.entries.append((name, f.ino))
        return first, nb

    def _finish_dirs(self):
        for node in self.inodes.values():
            if node.mode != MODE_DIR:
                continue
            nb = (len(node.entries) + DIR_PER_BLK - 1) // DIR_PER_BLK
            if nb > NDIRECT:
                raise ValueError("directory too large")
            for b in range(nb):
                img = bytearray(BLOCK)
                for slot, (name, ino) in enumerate(
                        node.entries[b * DIR_PER_BLK:(b + 1) * DIR_PER_BLK]):
                    raw = name.encode()
                    if not raw or len(raw) > 255:
                        raise ValueError("bad directory entry name")
                    e = slot * DIR_ENT
                    struct.pack_into("<I", img, e, ino)
                    img[e + 4] = len(raw)
                    img[e + 8:e + 8 + len(raw)] = raw
                bno = self._alloc(1)
                node.direct[b] = bno
                self.blocks[bno] = bytes(img)
            node.size = nb * BLOCK

    # ---- encoders ----
    def _inode_bytes(self, n: _Inode) -> bytes:
        p = bytearray(INODE_SIZE)
        p[0:4] = b"INOD"
        struct.pack_into("<IIIIII", p, 4, n.ino, n.mode, n.size, n.links,
                         self.mtime, self.mtime)
        struct.pack_into("<I", p, 28, n.crc)
        for i in range(NDIRECT):
            struct.pack_into("<I", p, 32 + i * 4, n.direct[i])
        struct.pack_into("<I", p, 80, n.indirect)
        struct.pack_into("<I", p, 124, crc32(bytes(p[:124])))
        return bytes(p)

    def _superblock(self, free: int, used: int) -> bytes:
        s = bytearray(512)
        s[0:4], s[4:8] = TFS_MAGIC, TFS_LABEL
        vals = [TFS_VERSION, BLOCK, self.total, free, INODES, used,
                JRNL_BLOCK, JRNL_BLOCKS, ITBL_BLOCK, ITBL_BLOCKS,
                DATA_BLOCK, self.data_blocks, ROOT_INO, 0, 0]
        for i, v in enumerate(vals):
            struct.pack_into("<I", s, 8 + i * 4, v)
        struct.pack_into("<I", s, 508, crc32(bytes(s[:508])))
        return bytes(s)

    CHUNK = 16384          # per-chunk CRC unit, must match CHUNK_BYTES in stage2
    MAX_CHUNKS = 120

    @staticmethod
    def boot_record(kernel_block: int, kernel: bytes) -> bytes:
        """v2: whole-image CRC32C plus a CRC32C per 16 KiB chunk so stage2
        can re-read and NAME a bad chunk. Falls back to v1 (no table) when
        the kernel needs more than MAX_CHUNKS chunks."""
        r = bytearray(512)
        r[0:4] = b"TBR1"
        chunks = (len(kernel) + Tfss.CHUNK - 1) // Tfss.CHUNK
        version = 2 if chunks <= Tfss.MAX_CHUNKS else 1
        struct.pack_into("<IIII", r, 4, version, kernel_block, len(kernel),
                         crc32c(kernel))
        if version == 2:
            struct.pack_into("<II", r, 20, Tfss.CHUNK, chunks)
            for i in range(chunks):
                part = kernel[i * Tfss.CHUNK:(i + 1) * Tfss.CHUNK]
                struct.pack_into("<I", r, 28 + 4 * i, crc32c(part))
        struct.pack_into("<I", r, 508, crc32c(bytes(r[:508])))
        return bytes(r)

    def build(self, kernel_block: int, kernel: bytes) -> bytes:
        """Return the volume image up to the last used block."""
        self._finish_dirs()
        used_data = self.next_block - DATA_BLOCK
        sb = self._superblock(self.data_blocks - used_data, len(self.inodes))
        rec = self.boot_record(kernel_block, kernel)
        out = {}
        out[SB_BLOCK] = (sb + rec).ljust(BLOCK, b"\x00")
        out[SB_MIRROR_BLOCK] = (sb + rec).ljust(BLOCK, b"\x00")
        for b in range(ITBL_BLOCKS):
            blk = bytearray(BLOCK)
            for k in range(BLOCK // INODE_SIZE):
                ino = b * (BLOCK // INODE_SIZE) + k
                if ino in self.inodes:
                    blk[k * INODE_SIZE:(k + 1) * INODE_SIZE] = \
                        self._inode_bytes(self.inodes[ino])
            out[ITBL_BLOCK + b] = bytes(blk)
        out.update(self.blocks)
        last = max(out)
        img = bytearray((last + 1) * BLOCK)
        for bno, data in out.items():
            img[bno * BLOCK:(bno + 1) * BLOCK] = data
        return bytes(img)


def build_system_volume(total_blocks: int, kernel: bytes,
                        userfile: bytes) -> bytes:
    """The drive-C image mkimage.py embeds: kernel + user archive files."""
    fs = Tfss(total_blocks)
    operation = fs.mkdir(fs.root, "operation")
    system = fs.mkdir(operation, "system")
    kblock, _ = fs.add_file(system, "kernel.bin", kernel)
    fs.add_file(system, "userarc.bin", userfile)
    return fs.build(kblock, kernel)
