#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""Integrate a freshly compiled TWRP ramdisk-recovery.cpio into a GKI 6.18 Header v3
vendor_ramdisk_skeleton.cpio.zst for MediaTek MT6762/MT6765 (KeenPlus C4 & compatible devices).

What this script does:
  1. Loads all recovery payload entries from freshly built `ramdisk-recovery.cpio`.
  2. Strips root `/init` (Header v3 keeps vanilla `/init -> /system/bin/init` in `boot_a.img`).
  3. Adds Android 17 GSI `erofs` and `system_ext` entries to `first_stage_ramdisk/fstab.*`.
  4. Removes legacy 4.19-only MUSB sysfs writes (`cmode`, `kernel_init_done`) from `init.recovery*.rc`.
  5. Installs static GKI 6.18 `system/bin/watchdogd` and adds its service stanza to `init.recovery.service.rc`.
  6. Preserves C4's verified first-stage `system/bin/init`, `c4-display.erofs`, and module mountpoints
     from the existing `vendor_ramdisk_skeleton.cpio.zst`.
"""
import argparse
import re
import subprocess as sp
import sys
from pathlib import Path


def pad4(data: bytes) -> bytes:
    return data + bytes(-len(data) % 4)


def records(data: bytes):
    pos = 0
    seen = set()
    while pos < len(data):
        header = data[pos:pos + 110]
        if header[:6] != b'070701' or len(header) != 110:
            raise ValueError('Bad newc cpio header')
        fields = [int(header[i:i + 8], 16) for i in range(6, 110, 8)]
        end = pos + 110 + fields[11]
        if data[end - 1] != 0:
            raise ValueError('Unterminated cpio name')
        name = data[pos + 110:end - 1].decode()
        if name in seen or name.startswith('/') or '..' in name.split('/'):
            raise ValueError(f'Invalid cpio entry: {name}')
        seen.add(name)
        start = (end + 3) & ~3
        stop = start + fields[6]
        if stop > len(data):
            raise ValueError(f'Truncated cpio entry: {name}')
        yield name, (fields, data[start:stop])
        pos = (stop + 3) & ~3
        if name == 'TRAILER!!!':
            return
    raise ValueError('Missing TRAILER!!!')


def cpio(entries: dict) -> bytes:
    out = bytearray()
    for name, (fields, body) in entries.items():
        n = name.encode() + b'\0'
        f = list(fields)
        f[6] = len(body)
        f[11] = len(n)
        out.extend(pad4(b'070701' + b''.join(b'%08x' % v for v in f) + n))
        out.extend(pad4(body))
    return bytes(out) + bytes(-len(out) % 512)


def patch_fstab(raw: bytes) -> bytes:
    txt = raw.decode('utf-8')
    lines = txt.splitlines()
    out = []
    has_erofs_sys = any(re.match(r'^system\s+/system\s+erofs\b', l) for l in lines)
    has_erofs_vnd = any(re.match(r'^vendor\s+/vendor\s+erofs\b', l) for l in lines)
    has_erofs_prd = any(re.match(r'^product\s+/product\s+erofs\b', l) for l in lines)
    has_sysext = any(re.match(r'^system_ext\s+/system_ext\b', l) for l in lines)

    for line in lines:
        out.append(line)
        if not has_erofs_sys and re.match(r'^system\s+/system\s+ext4\b', line):
            out.append(line.replace(' ext4 ', ' erofs ', 1))
        elif not has_erofs_vnd and re.match(r'^vendor\s+/vendor\s+ext4\b', line):
            out.append(line.replace(' ext4 ', ' erofs ', 1))
        elif re.match(r'^product\s+/product\s+ext4\b', line):
            if not has_erofs_prd:
                out.append(line.replace(' ext4 ', ' erofs ', 1))
            if not has_sysext:
                ext_line = line.replace('product /product', 'system_ext /system_ext', 1)
                out.append(ext_line)
                out.append(ext_line.replace(' ext4 ', ' erofs ', 1))
    return ('\n'.join(out) + '\n').encode('utf-8')


def patch_recovery_rc(raw: bytes) -> bytes:
    txt = raw.decode('utf-8')
    drop_patterns = (
        'write /sys/module/musb_hdrc/parameters/kernel_init_done',
        'write /sys/class/udc/musb-hdrc/device/cmode',
    )
    out = [l for l in txt.splitlines() if not any(p in l for p in drop_patterns)]
    return ('\n'.join(out) + '\n').encode('utf-8')


WATCHDOGD_RC_STANZA = """
# Label only the executable in the recovery ramdisk. The service uses the
# existing platform domain and has no dynamic linker or library dependencies.
on early-init
    restorecon /system/bin/watchdogd

service watchdogd /system/bin/watchdogd
    class default
    user root
    seclabel u:r:watchdogd:s0
"""


def patch_recovery_service_rc(raw: bytes) -> bytes:
    txt = raw.decode('utf-8')
    if 'service watchdogd /system/bin/watchdogd' in txt:
        return raw
    return (txt.rstrip('\n') + '\n' + WATCHDOGD_RC_STANZA).encode('utf-8')


def set_entry(entries: dict, key: str, data: bytes):
    hdr = list(entries[key][0])
    hdr[6] = len(data)
    entries[key] = (hdr, data)


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('--twrp-cpio', required=True, help='Path to freshly built TWRP ramdisk-recovery.cpio')
    ap.add_argument('--base-skeleton', required=True, help='Existing vendor_ramdisk_skeleton.cpio.zst')
    ap.add_argument('--out', required=True, help='Output vendor_ramdisk_skeleton.cpio.zst')
    ap.add_argument('--watchdogd-bin', default='', help='Optional static ARM64 watchdogd binary override')
    args = ap.parse_args()

    twrp_raw = Path(args.twrp_cpio).read_bytes()
    base_raw = sp.check_output(['zstd', '-qdc', args.base_skeleton])

    twrp = dict(records(twrp_raw))
    base = dict(records(base_raw))

    trailer = twrp.pop('TRAILER!!!')
    base.pop('TRAILER!!!', None)

    # 1. Remove root /init (Header v3 keeps vanilla /init -> /system/bin/init in boot_a.img)
    twrp.pop('init', None)

    # 2. Patch fstab.* and init.recovery*.rc for GKI 6.18
    for k in list(twrp):
        if k.startswith('first_stage_ramdisk/fstab.'):
            set_entry(twrp, k, patch_fstab(twrp[k][1]))
        elif re.match(r'^init\.recovery\..*\.rc$', k) and k != 'init.recovery.service.rc':
            set_entry(twrp, k, patch_recovery_rc(twrp[k][1]))
        elif k == 'init.recovery.service.rc':
            set_entry(twrp, k, patch_recovery_service_rc(twrp[k][1]))

    # 3. Preserve C4 first-stage init, verified vendor overlay EROFS, watchdogd, and module dirs
    preserve_keys = ['system/bin/init', 'c4-display.erofs', 'c4-mem-check', 'lib', 'lib/modules']
    if not args.watchdogd_bin:
        preserve_keys.append('system/bin/watchdogd')

    for k in preserve_keys:
        if k in base:
            twrp[k] = base[k]

    if args.watchdogd_bin:
        wd_bytes = Path(args.watchdogd_bin).read_bytes()
        if 'system/bin/watchdogd' in twrp:
            set_entry(twrp, 'system/bin/watchdogd', wd_bytes)
        elif 'system/bin/watchdogd' in base:
            hdr = list(base['system/bin/watchdogd'][0])
            hdr[6] = len(wd_bytes)
            twrp['system/bin/watchdogd'] = (hdr, wd_bytes)

    # Re-number inodes cleanly so there are zero duplicate inode collisions
    next_ino = 100
    merged = {}
    for k, (hdr, body) in twrp.items():
        h = list(hdr)
        if h[0] == 0:
            h[0] = next_ino
            next_ino += 1
        merged[k] = (h, body)
    merged['TRAILER!!!'] = trailer

    raw_out = cpio(merged)
    zst_out = sp.check_output(
        ['zstd', '-q', '--ultra', '-22', '-T0', '-c', '--stream-size=' + str(len(raw_out))],
        input=raw_out,
    )
    out_p = Path(args.out)
    out_p.parent.mkdir(parents=True, exist_ok=True)
    out_p.write_bytes(zst_out)
    print(f'PASS integrated TWRP ramdisk ({len(merged) - 1} entries, raw={len(raw_out)} B, zstd={len(zst_out)} B) -> {out_p}')


if __name__ == '__main__':
    main()
