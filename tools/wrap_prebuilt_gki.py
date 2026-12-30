#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""Repack ANY standard prebuilt Android 17 GKI 6.18 (KMI android17-6) kernel
into a KeenPlus C4 32 MiB AVB-signed boot_a.img — zero C compiler needed.

Why wrapping is needed on KeenPlus C4 (MT6762):
  C4's MediaTek LK bootloader hardcodes kernel_offset=0x40080000 (512 KiB
  aligned), whereas ARM64 GKI Image uses text_offset=0 and requires 2 MiB
  alignment (0x40200000). Prepending a 1.5 MiB (0x180000) header whose first
  instruction is `B +0x180000` preserves the GKI Image 100% bit-for-bit intact
  at 0x40200000 while satisfying LK's 0x40080000 load address and gzip
  decompression (~18 MiB < 32 MiB boot_a partition).

Usage:
  python3 tools/wrap_prebuilt_gki.py \
      --input /path/to/prebuilt/Image_or_Image.gz_or_boot.img \
      --base-boot /path/to/existing/boot_a.img \
      --out boot_a.img
"""
import argparse
import gzip
import hashlib
import os
import re
import shlex
import struct
import subprocess as sp
import sys
import tempfile
from pathlib import Path

DRAM = 0x40000000
LK_ENTRY = 0x40080000
GKI_ENTRY = 0x40200000
GAP = GKI_ENTRY - LK_ENTRY
KERNEL_MB = 0x07800000
ALIGN = 0x200000
MAGIC = b'ARM\x64'
ARM64_HDR = struct.Struct('<IIQQQ24s4sI')
BOOT_SIZE = 33554432


def run(*args: object) -> str:
    return sp.check_output([str(a) for a in args], text=True).strip()


def sha(data: bytes) -> str:
    return hashlib.sha256(data).hexdigest()


def extract_raw_image(inp: Path, work: Path, mk_dir: Path) -> bytes:
    raw = inp.read_bytes()
    # 1. Android boot.img -> unpack kernel first
    if raw[:8] == b'ANDROID!':
        unp = work / 'in_boot'
        run('python3', mk_dir / 'unpack_bootimg.py', '--boot_img', inp, '--out', unp)
        raw = (unp / 'kernel').read_bytes()
    # 2. Gzip-compressed kernel (Image.gz)
    if raw[:2] == b'\x1f\x8b':
        raw = gzip.decompress(raw)
    # 3. LZ4 legacy/frame compressed kernel (Image.lz4)
    elif raw[:4] in (b'\x02\x21\x4c\x18', b'\x04\x22\x4d\x18'):
        raw = sp.check_output(['lz4', '-dc'], input=raw)
    # 4. If already wrapped with our B +0x180000 trampoline, strip to raw GKI Image
    if len(raw) > GAP + ARM64_HDR.size and raw[56:60] == MAGIC and raw[GAP + 56:GAP + 60] == MAGIC:
        op = struct.unpack_from('<I', raw, 0)[0]
        if op == (0x14000000 | (GAP >> 2)):
            raw = raw[GAP:]
    return raw


def check_and_wrap_image(image: bytes) -> tuple[bytes, str]:
    if len(image) < ARM64_HDR.size:
        raise ValueError('Input is smaller than an ARM64 Image header')
    _, _, offset, size, flags, _, magic, _ = ARM64_HDR.unpack_from(image)
    if magic != MAGIC:
        raise ValueError(f'Not an ARM64 Linux Image (magic={magic!r})')
    if flags != 0xa:
        raise ValueError(f'Expected 4 KiB LE ARM64 GKI Image (flags=0xa), got {flags:#x}')
    if offset != 0 or (GKI_ENTRY - offset) % ALIGN != 0:
        raise ValueError(f'Unexpected GKI text_offset={offset:#x}')
    if not (len(image) <= size <= KERNEL_MB - GAP):
        raise ValueError(f'GKI image footprint {size:#x} exceeds C4 LK window {KERNEL_MB - GAP:#x}')

    m = re.search(rb'Linux version (\d+\.\d+\.\d+-[^\x00\r\n ]+)', image)
    kver = m.group(1).decode('ascii', 'replace') if m else 'unknown'
    header = ARM64_HDR.pack(
        0x14000000 | (GAP >> 2), 0, LK_ENTRY - DRAM, GAP + size, flags, bytes(24), MAGIC, 0
    )
    wrapped = header.ljust(GAP, b'\0') + image
    return wrapped, kver


def main() -> None:
    ap = argparse.ArgumentParser(description='Wrap any prebuilt GKI 6.18 Image for KeenPlus C4 boot_a.img')
    ap.add_argument('--input', required=True, type=Path, help='Prebuilt GKI Image, Image.gz, Image.lz4, or boot.img')
    ap.add_argument('--base-boot', required=True, type=Path, help='Existing C4 boot_a.img (for ramdisk & header metadata)')
    ap.add_argument('--out', required=True, type=Path, help='Output AVB-signed 32 MiB boot_a.img')
    ap.add_argument('--repo', type=Path, default=Path(__file__).resolve().parents[1], help='C4 repo root')
    args = ap.parse_args()

    mk_dir = args.repo / 'tools/aosp'
    avb_tool = args.repo / 'tools/aosp/avbtool.py'
    avb_key = args.repo / 'prebuilt/testkey_rsa2048.pem'

    with tempfile.TemporaryDirectory(prefix='c4-wrap-gki-') as td:
        work = Path(td)
        image = extract_raw_image(args.input.resolve(), work, mk_dir)
        wrapped, kver = check_and_wrap_image(image)
        print(f'Detected prebuilt GKI kernel: {kver} ({len(image)} bytes, sha256={sha(image)[:16]}...)')
        if '-android17-6-' not in kver:
            print(f'WARNING: kernel release "{kver}" does not contain "-android17-6-"; ensure KMI matches vendor_boot!', file=sys.stderr)

        kernel_gz = work / 'kernel.gz'
        gz_bytes = sp.check_output(['gzip', '-9', '-n', '-c'], input=wrapped)
        kernel_gz.write_bytes(gz_bytes)
        print(f'Wrapped gzip kernel: {len(gz_bytes)} bytes')

        base_dir = work / 'base_boot'
        b_args = shlex.split(run('python3', mk_dir / 'unpack_bootimg.py',
                                 '--boot_img', args.base_boot.resolve(),
                                 '--out', base_dir, '--format=mkbootimg'))
        bcmd = b_args[b_args.index('--cmdline') + 1]
        osv = b_args[b_args.index('--os_version') + 1]
        ospl = b_args[b_args.index('--os_patch_level') + 1]

        out_img = args.out.resolve()
        out_img.parent.mkdir(parents=True, exist_ok=True)
        run('python3', mk_dir / 'mkbootimg.py',
            '--header_version', '3',
            '--kernel', kernel_gz,
            '--ramdisk', base_dir / 'ramdisk',
            '--os_version', osv,
            '--os_patch_level', ospl,
            '--cmdline', bcmd,
            '--output', out_img)

        room = BOOT_SIZE - 69632 - out_img.stat().st_size
        if room <= 0:
            raise RuntimeError(f'boot image exceeds 32 MiB partition by {-room} bytes')

        run('python3', avb_tool, 'add_hash_footer',
            '--image', out_img, '--partition_name', 'boot', '--partition_size', BOOT_SIZE,
            '--algorithm', 'SHA256_RSA2048', '--key', avb_key, '--salt', sha(out_img.read_bytes()))
        verify_link = work / 'boot.img'
        verify_link.symlink_to(out_img)
        run('python3', avb_tool, 'verify_image', '--image', verify_link, '--key', avb_key)
        print(f'PASS created {out_img} ({BOOT_SIZE} bytes, headroom={room} bytes, sha256={sha(out_img.read_bytes())})')


if __name__ == '__main__':
    main()
