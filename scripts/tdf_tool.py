#!/usr/bin/env python3
"""
TavrixOS TDF prototype image builder / inspector.

Prototype only:
- 512-byte logical sectors
- 512 directory entries, 128 bytes each
- 64 KiB directory, CRC32C over the complete directory
- primary metadata at LBAs 1 and 2..129
- backup metadata in the final 129 sectors
- 1 MiB minimum partition alignment

The bootstrap sector is intentionally left zero-filled. Its BIOS stage-1
binary layout has not yet been specified.
"""
from __future__ import annotations

import argparse
import os
import struct
import sys
import uuid
from pathlib import Path

SECTOR_SIZE = 512
ENTRY_COUNT = 512
ENTRY_SIZE = 128
DIRECTORY_SIZE = ENTRY_COUNT * ENTRY_SIZE
DIRECTORY_SECTORS = DIRECTORY_SIZE // SECTOR_SIZE  # 128
ALIGNMENT_SECTORS = 2048  # 1 MiB at 512 bytes/sector
HEADER_LBA = 1
PRIMARY_DIRECTORY_LBA = 2
FIRST_USABLE_LBA = 2048
BACKUP_HEADER_SECTORS = 1
BACKUP_REGION_SECTORS = DIRECTORY_SECTORS + BACKUP_HEADER_SECTORS

# Provisional 8-byte signature. Not yet frozen as a public TDF standard.
MAGIC = b"TAVRIXTD"
VERSION_MAJOR = 0
VERSION_MINOR = 1
HEADER_SIZE = 512

# Header byte offsets, from the current TDF v0.1 draft.
OFF_HEADER_CRC = 108
OFF_DIRECTORY_CRC = 112

# Provisional, fixed partition type UUIDs for this prototype.
TYPE_IDS = {
    "TSP": uuid.UUID("8f5d3d10-5a76-4e11-9000-000000000001"),
    "TAVRIX_OS": uuid.UUID("8f5d3d10-5a76-4e11-9000-000000000002"),
    "TAVRIX_DATA": uuid.UUID("8f5d3d10-5a76-4e11-9000-000000000003"),
    "TAVRIX_RECOVERY": uuid.UUID("8f5d3d10-5a76-4e11-9000-000000000004"),
    "TAVRIX_RESERVED": uuid.UUID("8f5d3d10-5a76-4e11-9000-000000000005"),
    "TAVRIX_OTHER": uuid.UUID("8f5d3d10-5a76-4e11-9000-000000000006"),
}
ATTR_HIDDEN = 1 << 0
ATTR_READ_ONLY = 1 << 1
ATTR_SYSTEM = 1 << 2
ATTR_BOOTABLE = 1 << 3
ATTR_NO_DRIVE_LETTER = 1 << 4

CRC32C_POLY = 0x82F63B78


def crc32c(data: bytes) -> int:
    """CRC-32C (Castagnoli), reflected polynomial 0x82F63B78."""
    crc = 0xFFFFFFFF
    for byte in data:
        crc ^= byte
        for _ in range(8):
            crc = (crc >> 1) ^ (CRC32C_POLY if crc & 1 else 0)
    return crc ^ 0xFFFFFFFF


def disk_geometry(total_lbas: int) -> dict[str, int]:
    backup_header_lba = total_lbas - 1
    backup_directory_lba = backup_header_lba - DIRECTORY_SECTORS
    last_usable_lba = backup_directory_lba - 1
    if total_lbas <= FIRST_USABLE_LBA + BACKUP_REGION_SECTORS:
        raise ValueError("Disk is too small for TDF metadata and usable space.")
    return {
        "total_lbas": total_lbas,
        "primary_directory_lba": PRIMARY_DIRECTORY_LBA,
        "backup_directory_lba": backup_directory_lba,
        "backup_header_lba": backup_header_lba,
        "first_usable_lba": FIRST_USABLE_LBA,
        "last_usable_lba": last_usable_lba,
    }


def make_entry(type_id: uuid.UUID, first_lba: int, last_lba: int,
               name: str, attributes: int = 0,
               unique_id: uuid.UUID | None = None) -> bytes:
    if first_lba < FIRST_USABLE_LBA or last_lba < first_lba:
        raise ValueError("Invalid partition LBA range.")
    encoded_name = name.encode("utf-8")
    if len(encoded_name) >= 64:
        raise ValueError("Partition name must fit in 63 UTF-8 bytes plus NUL.")
    entry = bytearray(ENTRY_SIZE)
    entry[0:16] = type_id.bytes
    entry[16:32] = (unique_id or uuid.uuid4()).bytes
    struct.pack_into("<QQQ", entry, 32, first_lba, last_lba, attributes)
    entry[56:56 + len(encoded_name)] = encoded_name
    # Entry CRC is calculated over all 128 bytes with its own field zero.
    struct.pack_into("<I", entry, 120, 0)
    struct.pack_into("<I", entry, 120, crc32c(entry))
    return bytes(entry)


def make_directory(entries: list[bytes]) -> bytes:
    if len(entries) > ENTRY_COUNT:
        raise ValueError("Too many partition entries.")
    directory = bytearray(DIRECTORY_SIZE)
    for index, entry in enumerate(entries):
        if len(entry) != ENTRY_SIZE:
            raise ValueError("Each directory entry must be exactly 128 bytes.")
        start = index * ENTRY_SIZE
        directory[start:start + ENTRY_SIZE] = entry
    return bytes(directory)


def make_header(geometry: dict[str, int], directory_crc: int,
                generation: int = 1) -> bytes:
    header = bytearray(HEADER_SIZE)
    header[0:8] = MAGIC
    struct.pack_into("<HHII", header, 8,
                     VERSION_MAJOR, VERSION_MINOR, HEADER_SIZE, 0)
    header[20:36] = uuid.uuid4().bytes
    struct.pack_into("<QIIII", header, 36,
                     geometry["total_lbas"], SECTOR_SIZE,
                     ENTRY_COUNT, ENTRY_SIZE,
                     geometry["primary_directory_lba"])
    struct.pack_into("<I", header, 64, DIRECTORY_SECTORS)
    struct.pack_into("<QQQQQ", header, 68,
                     geometry["backup_directory_lba"],
                     geometry["backup_header_lba"],
                     geometry["first_usable_lba"],
                     geometry["last_usable_lba"],
                     generation)
    struct.pack_into("<II", header, OFF_HEADER_CRC, 0, directory_crc)
    # Reserved bytes 116..511 remain zero.
    struct.pack_into("<I", header, OFF_HEADER_CRC, crc32c(header))
    return bytes(header)


def validate_entry(entry: bytes, index: int) -> dict | None:
    if entry == bytes(ENTRY_SIZE):
        return None  # An unused slot is exactly 128 zero bytes.
    stored_crc, = struct.unpack_from("<I", entry, 120)
    check = bytearray(entry)
    struct.pack_into("<I", check, 120, 0)
    if crc32c(check) != stored_crc:
        raise ValueError(f"Entry {index}: CRC32C mismatch.")
    if entry[124:128] != bytes(4):
        raise ValueError(f"Entry {index}: reserved field is not zero.")
    type_id = uuid.UUID(bytes=entry[0:16])
    unique_id = uuid.UUID(bytes=entry[16:32])
    first_lba, last_lba, attributes = struct.unpack_from("<QQQ", entry, 32)
    raw_name = entry[56:120].split(b"\0", 1)[0]
    try:
        name = raw_name.decode("utf-8")
    except UnicodeDecodeError as exc:
        raise ValueError(f"Entry {index}: invalid UTF-8 partition name.") from exc
    return {
        "index": index, "type_id": str(type_id), "unique_id": str(unique_id),
        "first_lba": first_lba, "last_lba": last_lba,
        "attributes": attributes, "name": name,
    }


def validate_header(header: bytes, expected_total_lbas: int | None = None) -> dict:
    if len(header) != HEADER_SIZE:
        raise ValueError("Header must be exactly 512 bytes.")
    if header[0:8] != MAGIC:
        raise ValueError("Invalid TDF magic signature.")
    major, minor, header_size, flags = struct.unpack_from("<HHII", header, 8)
    if (major, minor) != (VERSION_MAJOR, VERSION_MINOR):
        raise ValueError(f"Unsupported TDF version {major}.{minor}.")
    if header_size != HEADER_SIZE:
        raise ValueError("Invalid header size.")
    if flags != 0:
        raise ValueError("Unknown header flags in prototype.")
    if header[116:] != bytes(HEADER_SIZE - 116):
        raise ValueError("Header reserved bytes are not zero.")

    check = bytearray(header)
    stored_header_crc, = struct.unpack_from("<I", check, OFF_HEADER_CRC)
    struct.pack_into("<I", check, OFF_HEADER_CRC, 0)
    if crc32c(check) != stored_header_crc:
        raise ValueError("Header CRC32C mismatch.")

    total_lbas, sector_size, entry_count, entry_size, primary_dir = \
        struct.unpack_from("<QIIII", header, 36)
    directory_sectors, = struct.unpack_from("<I", header, 64)
    backup_dir, backup_header, first_usable, last_usable, generation = \
        struct.unpack_from("<QQQQQ", header, 68)
    directory_crc, = struct.unpack_from("<I", header, OFF_DIRECTORY_CRC)

    if sector_size != SECTOR_SIZE:
        raise ValueError("Unsupported logical sector size.")
    if entry_count != ENTRY_COUNT or entry_size != ENTRY_SIZE:
        raise ValueError("Unexpected partition directory geometry.")
    if directory_sectors != DIRECTORY_SECTORS:
        raise ValueError("Invalid directory sector count.")
    if primary_dir != PRIMARY_DIRECTORY_LBA:
        raise ValueError("Invalid primary directory LBA.")
    geometry = disk_geometry(total_lbas)
    for key, actual in (
        ("backup_directory_lba", backup_dir),
        ("backup_header_lba", backup_header),
        ("first_usable_lba", first_usable),
        ("last_usable_lba", last_usable),
    ):
        if geometry[key] != actual:
            raise ValueError(f"Invalid {key}.")
    if expected_total_lbas is not None and total_lbas != expected_total_lbas:
        raise ValueError("Header disk size does not match image file size.")
    return {
        "total_lbas": total_lbas, "directory_crc": directory_crc,
        "generation": generation, "geometry": geometry,
    }


def validate_directory(directory: bytes, header_info: dict) -> list[dict]:
    if len(directory) != DIRECTORY_SIZE:
        raise ValueError("Directory must be exactly 64 KiB.")
    if crc32c(directory) != header_info["directory_crc"]:
        raise ValueError("Directory CRC32C mismatch.")
    geometry = header_info["geometry"]
    partitions = []
    unique_ids = set()
    for i in range(ENTRY_COUNT):
        start = i * ENTRY_SIZE
        item = validate_entry(directory[start:start + ENTRY_SIZE], i)
        if item is None:
            continue
        if item["unique_id"] in unique_ids:
            raise ValueError(f"Entry {i}: duplicate partition unique ID.")
        unique_ids.add(item["unique_id"])
        first, last = item["first_lba"], item["last_lba"]
        if first < geometry["first_usable_lba"] or last > geometry["last_usable_lba"]:
            raise ValueError(f"Entry {i}: partition outside usable disk range.")
        if first > last:
            raise ValueError(f"Entry {i}: invalid LBA range.")
        if first % ALIGNMENT_SECTORS != 0:
            raise ValueError(f"Entry {i}: partition start is not 1 MiB aligned.")
        partitions.append(item)

    ordered = sorted(partitions, key=lambda p: p["first_lba"])
    for previous, current in zip(ordered, ordered[1:]):
        if current["first_lba"] <= previous["last_lba"]:
            raise ValueError(
                f"Partitions overlap: {previous['name']} and {current['name']}."
            )
    return ordered


def read_copy(file_obj, total_lbas: int, which: str) -> tuple[dict, list[dict]]:
    if which == "primary":
        header_lba, directory_lba = HEADER_LBA, PRIMARY_DIRECTORY_LBA
    else:
        header_lba = total_lbas - 1
        directory_lba = header_lba - DIRECTORY_SECTORS
    file_obj.seek(header_lba * SECTOR_SIZE)
    header = file_obj.read(HEADER_SIZE)
    info = validate_header(header, total_lbas)
    file_obj.seek(directory_lba * SECTOR_SIZE)
    directory = file_obj.read(DIRECTORY_SIZE)
    partitions = validate_directory(directory, info)
    return info, partitions


def build_table(total_lbas: int,
                partitions: list[tuple[str, int, int, str, int]],
                generation: int = 1) -> dict:
    """Build a complete TDF metadata set in memory (used by TavrixOS
    mkimage.py so the image builder and this tool share ONE encoder).

    partitions: (type name from TYPE_IDS, first_lba, last_lba, label,
    attributes). Returns header/directory bytes plus the LBAs the
    primary and backup copies belong at. The result is validated with
    the same code that inspects real images."""
    geometry = disk_geometry(total_lbas)
    entries = [make_entry(TYPE_IDS[t], first, last, label, attrs)
               for (t, first, last, label, attrs) in partitions]
    directory = make_directory(entries)
    header = make_header(geometry, crc32c(directory), generation)
    info = validate_header(header, total_lbas)
    validate_directory(directory, info)
    return {
        "header": header,
        "directory": directory,
        "geometry": geometry,
        "primary_header_lba": HEADER_LBA,
        "primary_directory_lba": PRIMARY_DIRECTORY_LBA,
        "backup_directory_lba": geometry["backup_directory_lba"],
        "backup_header_lba": geometry["backup_header_lba"],
    }


def create_image(path: Path, size_mib: int, tsp_size_mib: int) -> None:
    if size_mib <= 0 or tsp_size_mib <= 0:
        raise ValueError("Disk and TSP sizes must be positive.")
    total_bytes = size_mib * 1024 * 1024
    if total_bytes % SECTOR_SIZE:
        raise ValueError("Image size must be a multiple of 512 bytes.")
    total_lbas = total_bytes // SECTOR_SIZE
    geometry = disk_geometry(total_lbas)

    tsp_sectors = tsp_size_mib * 1024 * 1024 // SECTOR_SIZE
    tsp_first = FIRST_USABLE_LBA
    tsp_last = tsp_first + tsp_sectors - 1
    if tsp_last > geometry["last_usable_lba"]:
        raise ValueError("TSP does not fit in the requested disk image.")
    entry = make_entry(
        TYPE_IDS["TSP"], tsp_first, tsp_last, "TSP",
        ATTR_HIDDEN | ATTR_READ_ONLY | ATTR_SYSTEM | ATTR_NO_DRIVE_LETTER
    )
    directory = make_directory([entry])
    directory_crc = crc32c(directory)
    primary_header = make_header(geometry, directory_crc, generation=1)
    backup_header = primary_header

    path.parent.mkdir(parents=True, exist_ok=True)
    with path.open("wb") as f:
        f.truncate(total_bytes)  # Sparse file on filesystems that support it.
        # LBA 0: reserved for the future BIOS bootstrap; zero-filled for now.
        f.seek(HEADER_LBA * SECTOR_SIZE)
        f.write(primary_header)
        f.seek(PRIMARY_DIRECTORY_LBA * SECTOR_SIZE)
        f.write(directory)
        f.seek(geometry["backup_directory_lba"] * SECTOR_SIZE)
        f.write(directory)
        f.seek(geometry["backup_header_lba"] * SECTOR_SIZE)
        f.write(backup_header)
        f.flush()
        os.fsync(f.fileno())


def inspect_image(path: Path) -> dict:
    size = path.stat().st_size
    if size % SECTOR_SIZE:
        raise ValueError("Image file size is not a multiple of 512 bytes.")
    total_lbas = size // SECTOR_SIZE
    with path.open("rb") as f:
        primary_info, primary_parts = read_copy(f, total_lbas, "primary")
        backup_info, backup_parts = read_copy(f, total_lbas, "backup")
    if primary_info["generation"] != backup_info["generation"]:
        raise ValueError("Primary/backup generation mismatch.")
    if primary_parts != backup_parts:
        raise ValueError("Primary and backup partition directories differ.")
    return {
        "size_bytes": size,
        "total_lbas": total_lbas,
        "generation": primary_info["generation"],
        "partitions": primary_parts,
        "primary_backup_valid": True,
    }


def main() -> int:
    parser = argparse.ArgumentParser(description="TavrixOS TDF v0.1 prototype tool")
    sub = parser.add_subparsers(dest="command", required=True)
    create = sub.add_parser("create", help="Create a TDF disk image")
    create.add_argument("image", type=Path)
    create.add_argument("--size-mib", type=int, default=1024)
    create.add_argument("--tsp-size-mib", type=int, default=500)
    inspect = sub.add_parser("inspect", help="Validate and inspect a TDF image")
    inspect.add_argument("image", type=Path)
    args = parser.parse_args()

    try:
        if args.command == "create":
            create_image(args.image, args.size_mib, args.tsp_size_mib)
            print(f"Created TDF prototype image: {args.image}")
        else:
            result = inspect_image(args.image)
            print(f"Image size: {result['size_bytes']:,} bytes")
            print(f"Logical sectors: {result['total_lbas']:,}")
            print(f"Generation: {result['generation']}")
            print("Primary and backup metadata: VALID")
            for p in result["partitions"]:
                print(
                    f"Partition {p['index']}: {p['name']} | "
                    f"LBA {p['first_lba']:,}..{p['last_lba']:,} | "
                    f"{p['last_lba'] - p['first_lba'] + 1:,} sectors | "
                    f"type {p['type_id']}"
                )
        return 0
    except (OSError, ValueError) as exc:
        print(f"ERROR: {exc}", file=sys.stderr)
        return 2


if __name__ == "__main__":
    raise SystemExit(main())
