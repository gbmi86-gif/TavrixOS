#!/usr/bin/env python3
"""scripts/sign_userarc.py - ed25519 signature for the USERARC archive.

0.22.0 security path, second instalment: the ring-3 archive (TVRA, the
first 64 sectors of the USERARC reservation) is signed at build time and
the record lands in the LAST sector of the USERARC partition:

  offset 0    magic "TVSG", version (u32)
  offset 8    archive_len u32 (= 32768), sig_len u32 (= 64)
  offset 16   sig[64]   ed25519 (RFC 8032) over the archive bytes
  offset 80   pub[32]   must match the trusted pubkey baked into
                        user/uload.c - the kernel refuses a record whose
                        pubkey is not the anchor
  offset 508  crc32(record[:508])

user/uload.c refuses to start ring-3 programs when a record is present
but fails verification (tampered archive or wrong key). An archive with
NO record is legacy: allowed with a loud [sec] warning - re-run
mkimage.py, which signs automatically since 0.22.0.

The DEV seed below is the trust anchor of this pipeline and MUST stay in
sync with TRUSTED_PUB in user/uload.c (rotate both together, then
rebuild). It is committed on purpose: this is the build-side key of a
hobby kernel's first signing chain, not a production secret.
"""
import hashlib
import struct
import zlib

# ---------------------------------------------------------------------------
# ed25519 (RFC 8032) reference implementation - hashlib only, no deps
# ---------------------------------------------------------------------------
_p = 2 ** 255 - 19
_q = 2 ** 252 + 27742317777372353535851937790883648493
_d = -121665 * pow(121666, _p - 2, _p) % _p
_I = pow(2, (_p - 1) // 4, _p)


def _inv(x):
    return pow(x, _p - 2, _p)


def _recover_x(y, sign):
    if y >= _p:
        return None
    x2 = (y * y - 1) * _inv(_d * y * y + 1)
    if x2 == 0:
        return None if sign else 0
    x = pow(x2, (_p + 3) // 8, _p)
    if (x * x - x2) % _p != 0:
        x = x * _I % _p
    if (x * x - x2) % _p != 0:
        return None
    if (x & 1) != sign:
        x = _p - x
    return x


_g_y = 4 * pow(5, _p - 2, _p) % _p
_G = (_recover_x(_g_y, 0), _g_y, 1, 0)
_G = (_G[0], _G[1], 1, _G[0] * _G[1] % _p)


def _add(P, Q):
    a = (P[1] - P[0]) * (Q[1] - Q[0]) % _p
    b = (P[1] + P[0]) * (Q[1] + Q[0]) % _p
    c = 2 * P[3] * Q[3] * _d % _p
    dd = 2 * P[2] * Q[2] % _p
    e, f, g, h = b - a, dd - c, dd + c, b + a
    return (e * f % _p, g * h % _p, f * g % _p, e * h % _p)


def _mul(s, P):
    Q = (0, 1, 1, 0)
    while s > 0:
        if s & 1:
            Q = _add(Q, P)
        P = _add(P, P)
        s >>= 1
    return Q


def _compress(P):
    zinv = _inv(P[2])
    x, y = P[0] * zinv % _p, P[1] * zinv % _p
    return int.to_bytes(y | ((x & 1) << 255), 32, "little")


def _decompress(s):
    if len(s) != 32:
        return None
    y = int.from_bytes(s, "little")
    sign = y >> 255
    y &= (1 << 255) - 1
    x = _recover_x(y, sign)
    if x is None:
        return None
    return (x, y, 1, x * y % _p)


def _expand(seed):
    h = hashlib.sha512(seed).digest()
    a = int.from_bytes(h[:32], "little")
    a &= (1 << 254) - 8
    a |= 1 << 254
    return a, h[32:]


def ed25519_pub(seed):
    a, _ = _expand(seed)
    return _compress(_mul(a, _G))


def ed25519_sign(seed, msg):
    a, prefix = _expand(seed)
    A = _compress(_mul(a, _G))
    r = int.from_bytes(hashlib.sha512(prefix + msg).digest(), "little") % _q
    R = _compress(_mul(r, _G))
    h = int.from_bytes(hashlib.sha512(R + A + msg).digest(), "little") % _q
    s = (r + h * a) % _q
    return R + int.to_bytes(s, 32, "little")


def ed25519_verify(pub, msg, sig):
    A = _decompress(pub)
    if A is None or len(sig) != 64:
        return False
    R = _decompress(sig[:32])
    if R is None:
        return False
    s = int.from_bytes(sig[32:], "little")
    if s >= _q:
        return False
    h = int.from_bytes(hashlib.sha512(sig[:32] + pub + msg).digest(),
                       "little") % _q
    return _peq(_add(R, _mul(h, A)), _mul(s, _G))


def _peq(P, Q):
    return ((P[0] * Q[2] - Q[0] * P[2]) % _p == 0 and
            (P[1] * Q[2] - Q[1] * P[2]) % _p == 0)


# ---------------------------------------------------------------------------
# build-side signing chain
# ---------------------------------------------------------------------------
DEV_SEED = bytes.fromhex(
    "2fad7dcfce42586c8dbdee9cb66845344649ee8eb69d9d653a72b104f971057d")

USERARC_START_LBA = 0x18000            # same reservation as mkimage.py
USERARC_SIZE_LBA = 0x1000
ARCHIVE_LEN = 64 * 512                 # ULOAD_SECTORS * 512 - keep in sync
SIG_MAGIC = b"TVSG"
SIG_VERSION = 1

# 0.25.0 security instalment 3: per-binary signature table ("TFSC").
# 8-sector window right before the TVSG record sector; one 88-byte
# record per program: name[16] + size u32 + byte-offset u32 + sig[64]
# (crypto/tfsec.c parses this EXACT layout - keep them in sync).
TFSC_MAGIC = b"TFSC"
TFSC_VERSION = 1
TFSC_REL_LBA = 4080                    # table = 4080..4087, TVSG at 4095
TFSC_REC = 88
TFSC_MAX = 9   # 0.32.0: 9 ring-3 programs (icondemo joined)


def tfsc_table(archive: bytes) -> bytes:
    """4 KiB TFSC block: header + one ed25519 record per TVRA dir entry;
    each signature covers archive[off .. off+size) - the exact bytes the
    loader maps for that binary."""
    if len(archive) < 1024:
        raise SystemExit("archive too short for a TVRA directory")
    magic, ver, count = struct.unpack_from("<III", archive, 0)
    if magic != 0x41525654 or ver != 2:
        raise SystemExit("not a TVRA v2 archive - run mkimage.py first")
    if count == 0 or count > TFSC_MAX:
        raise SystemExit(f"bad program count {count}")
    out = bytearray(struct.pack("<IIII", 0x43534654, TFSC_VERSION,
                                count, 0))
    for i in range(count):
        e = archive[512 + i * 36:512 + (i + 1) * 36]
        name, size, off = e[:16], struct.unpack_from("<I", e, 16)[0], \
            struct.unpack_from("<I", e, 28)[0]
        n = name.split(b"\x00")[0].decode()
        if size == 0 or off * 512 + size > len(archive):
            raise SystemExit(f"{n}: dir entry out of archive bounds")
        # the dir entry's off is in SECTORS; the TFSC record stores the
        # BYTE offset (crypto/tfsec.c indexes archive + off directly)
        sig = ed25519_sign(DEV_SEED, archive[off * 512:off * 512 + size])
        rec = name[:16] + struct.pack("<II", size, off * 512) + sig
        assert len(rec) == TFSC_REC
        out += rec
    out += b"\x00" * (4096 - len(out))
    return bytes(out)


def stamp_tfsc_bytes(img: bytearray,
                     start_lba: int = USERARC_START_LBA) -> bytearray:
    """stamp the per-binary TFSC table into a raw image (tavrix.img /
    tavrix.iso); lives at USERARC LBA 4080, 8 sectors, right before the
    TVSG record at 4095."""
    off = (start_lba + TFSC_REL_LBA) * 512
    if len(img) < off + 4096:
        img.extend(b"\x00" * (off + 4096 - len(img)))
    aoff = start_lba * 512
    img[off:off + 4096] = tfsc_table(img[aoff:aoff + ARCHIVE_LEN])
    return img


def trusted_pub() -> bytes:
    return ed25519_pub(DEV_SEED)


def sig_record(archive: bytes) -> bytes:
    """one 512B sector: magic|ver|len|sig_len|sig[64]|pub[32]|...|crc32"""
    msg = bytes(archive[:ARCHIVE_LEN])
    if len(msg) < ARCHIVE_LEN:
        raise SystemExit("archive shorter than 64 sectors - cannot sign")
    if not ed25519_verify(trusted_pub(), msg, ed25519_sign(DEV_SEED, msg)):
        raise SystemExit("self-check failed - signer broken")
    rec = bytearray(512)
    rec[0:4] = SIG_MAGIC
    struct.pack_into("<I", rec, 4, SIG_VERSION)
    struct.pack_into("<I", rec, 8, ARCHIVE_LEN)
    struct.pack_into("<I", rec, 12, 64)
    rec[16:80] = ed25519_sign(DEV_SEED, msg)
    rec[80:112] = trusted_pub()
    struct.pack_into("<I", rec, 508,
                     zlib.crc32(bytes(rec[:508])) & 0xFFFFFFFF)
    return bytes(rec)


def stamp_bytes(img: bytearray,
                start_lba: int = USERARC_START_LBA) -> bytearray:
    """stamp the sig sector into a raw image (tavrix.img / tavrix.iso);
    the record lives at the LAST sector of the USERARC reservation, both
    layouts put the archive at LBA 0x18000 (512B media)."""
    off = (start_lba + USERARC_SIZE_LBA - 1) * 512
    if len(img) < off + 512:
        # the ISO layout ends near the archive - extend to the record
        # (trailing bytes are inert for El Torito / QEMU raw reading)
        img.extend(b"\x00" * (off + 512 - len(img)))
    aoff = start_lba * 512
    img[off:off + 512] = sig_record(img[aoff:aoff + ARCHIVE_LEN])
    return img


if __name__ == "__main__":
    import sys
    cmd = sys.argv[1] if len(sys.argv) > 1 else "pub"
    if cmd == "pub":
        print("TRUSTED_PUB =", ", ".join(
            "0x%02x" % b for b in trusted_pub()))
    elif cmd == "stamp" and len(sys.argv) == 3:
        path = sys.argv[2]
        buf = bytearray(open(path, "rb").read())
        stamp_bytes(buf)
        open(path, "wb").write(buf)
        print("[sign] %s: TVSG record at LBA %d (pub %s...)" % (
            path, USERARC_START_LBA + USERARC_SIZE_LBA - 1,
            trusted_pub()[:8].hex()))
    else:
        raise SystemExit("usage: sign_userarc.py [pub | stamp <image>]")
