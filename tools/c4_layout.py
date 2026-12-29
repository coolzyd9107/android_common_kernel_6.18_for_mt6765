"""MT6762 C4 boot-v2 handoff. No device I/O. All ranges are half-open."""
import gzip
import hashlib
import struct
from pathlib import Path

DRAM = 0x40000000
LK_ENTRY = 0x40080000
KERNEL_MB = 0x07800000
DTB = 0x47880000
DTB_MB = 0x80000
RAMDISK = 0x51b00000
RAMDISK_MB = 0x4000000
GKI_ENTRY = 0x40200000
GAP = GKI_ENTRY - LK_ENTRY
ALIGN = 0x200000
MAGIC = b"ARM\x64"
ARM64 = struct.Struct("<IIQQQ24s4sI")
TARGET_SHA = "492b726599a757f388de0120623f3c25ea2bb611dceed609989c7cbad0f8c1ac"

def require(ok, msg):
    if not ok:
        raise ValueError(msg)

def check_layout(addr, dtb, tags, rd, dt_size, rd_size):
    # The observed LK allocator picked these mblocks on both failure and rollback.
    require(addr == LK_ENTRY, f"LK mt_boot.c:506 rejects kernel_addr={addr:#x}, expected {LK_ENTRY:#x}")
    require(dtb == tags == DTB and rd == RAMDISK, "C4 tags/DTB/ramdisk addresses changed")
    require(addr + KERNEL_MB <= dtb, "LK kernel reservation overlaps DTB")
    require(0 < dt_size <= DTB_MB and dtb + DTB_MB <= 0x47c80000, "DTB reservation")
    require(0 < rd_size <= RAMDISK_MB and 0x50b00000 <= rd, "ramdisk reservation")

def check_image(image):
    require(len(image) >= ARM64.size, "truncated Image")
    _, _, offset, size, flags, _, magic, _ = ARM64.unpack_from(image)
    require(magic == MAGIC and flags == 0xa, "expected LE ARM64 4 KiB Image")
    require(offset == 0 and (GKI_ENTRY - offset) % ALIGN == 0, "GKI text offset/alignment")
    require(len(image) <= size <= KERNEL_MB - GAP, "GKI footprint outside LK mblock")
    return size, flags

def wrap(image):
    """Use B (no link, no copy, no register writes) to enter the intact Image."""
    size, flags = check_image(image)
    require(64 <= GAP < (1 << 27) and GAP % 4 == 0, "A64 B target out of range")
    header = ARM64.pack(0x14000000 | (GAP >> 2), 0, LK_ENTRY - DRAM, GAP + size,
                        flags, bytes(24), MAGIC, 0)
    return header.ljust(GAP, b"\0") + image

def check_payload(payload, image):
    require(len(payload) >= GAP + ARM64.size, "missing C4 entry or GKI")
    op, next_word, off, span, flags, reserved, magic, pe = ARM64.unpack_from(payload)
    require(op >> 26 == 0b000101, "entry is not an A64 B")
    imm = op & 0x03ffffff
    if imm & 0x02000000:
        imm -= 0x04000000
    target = LK_ENTRY + imm * 4
    require(target == GKI_ENTRY, "incorrect branch target")
    require(off == LK_ENTRY - DRAM and (LK_ENTRY - off) % ALIGN == 0, "bad outer text offset")
    require(magic == MAGIC and not (next_word or pe or any(reserved)), "bad outer header")
    size, gflags = check_image(image)
    require(flags == gflags and span == GAP + size <= KERNEL_MB, "bad outer footprint")
    require(not any(payload[64:GAP]), "nonzero alignment padding")
    require(payload[GAP:] == image, "GKI differs from Google Image")
    return dict(lk_entry=hex(LK_ENTRY), instruction=hex(op), gki_entry=hex(target),
                gki_sha256=hashlib.sha256(image).hexdigest(), gki_bytes=len(image),
                gki_footprint=size, outer_footprint=span, kernel_end_exclusive=hex(LK_ENTRY+span),
                lk_reserved_end_exclusive=hex(LK_ENTRY+KERNEL_MB), dtb=hex(DTB), ramdisk=hex(RAMDISK))

def inspect(path, original):
    boot = Path(path).read_bytes()
    require(len(boot) == 33554432 and boot[:8] == b'ANDROID!', "C4 boot size or magic")
    k, addr, r, rd, second, _, tags, page, version = struct.unpack_from("<9I", boot, 8)
    ds, dtb = struct.unpack_from("<IQ", boot, 1648)
    require(page == 2048 and version == 2 and not second and 0 < k <= len(boot)-page, "boot v2 header")
    check_layout(addr, dtb, tags, rd, ds, r)
    require(hashlib.sha256(original).hexdigest() == TARGET_SHA, "unrecognized reference Image.gz")
    kernel = boot[page:page+k]
    payload = gzip.decompress(kernel)
    report = check_payload(payload, gzip.decompress(original))
    report["kernel_gz_sha256"] = hashlib.sha256(kernel).hexdigest()
    return report
