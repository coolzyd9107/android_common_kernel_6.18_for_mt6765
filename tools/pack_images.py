#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""Pack and AVB-sign boot_a.img, vendor_boot_a.img, and vbmeta_a.img for KeenPlus C4."""
import argparse
import gzip
import hashlib
import json
import os
import shlex
import struct
import subprocess as sp
import sys
from pathlib import Path

BOOT_SIZE = 33554432        # 32 MiB
VBOOT_SIZE = 67108864       # 64 MiB
VBMETA_SIZE = 8388608       #  8 MiB

BOOT_CMDLINE = (
    'loglevel=4 log_buf_len=2M printk.devkmsg=on panic=8 '
    '8250.nr_uarts=2 watchdog.open_timeout=180 '
    'regulator_ignore_unused clk_ignore_unused pd_ignore_unused '
    'cpuidle.off=1 mem_sleep_default=s2idle pm_async=off'
)
VENDOR_CMDLINE = 'bootopt=64S3,32N2,64N2 buildvariant=user transparent_hugepage=never'
OS_VERSION = '12.0.0'
OS_PATCH_LEVEL = '2023-03'


def sha(p: Path) -> str:
    return hashlib.sha256(p.read_bytes()).hexdigest()


def run(*args) -> str:
    return sp.check_output([str(a) for a in args], text=True)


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
            if any(data[pos:]):
                raise ValueError('Unexpected trailing bytes after TRAILER!!!')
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


def build_module_metadata(mod_dir: Path, normal_load: list[str], recovery_load: list[str]):
    ko_files = sorted(mod_dir.glob('*.ko'))
    ko_map = {p.name: p for p in ko_files}
    assert len(ko_map) == 69, f'Expected 69 modules, got {len(ko_map)}'

    # Map normalized module name -> filename.ko
    by_modname = {}
    for p in ko_files:
        mname = run('modinfo', '-F', 'name', p).strip().replace('-', '_')
        by_modname[mname] = p.name

    deps_lines = []
    alias_lines = []
    for p in ko_files:
        raw_deps = run('modinfo', '-F', 'depends', p).strip()
        dep_names = [by_modname[d.replace('-', '_')] for d in raw_deps.split(',') if d]
        deps_lines.append(f'{p.name}:' + (' ' + ' '.join(dep_names) if dep_names else ''))
        mname = run('modinfo', '-F', 'name', p).strip().replace('-', '_')
        for al in run('modinfo', '-F', 'alias', p).splitlines():
            if al.strip():
                alias_lines.append(f'alias {al.strip()} {mname}')

    for name in normal_load + recovery_load:
        assert name in ko_map, f'Load list references missing module: {name}'

    return (
        ko_map,
        ('\n'.join(deps_lines) + '\n').encode(),
        ('\n'.join(alias_lines) + '\n').encode(),
        b'',
    )


def build_vanilla_boot_ramdisk() -> bytes:
    """Build a clean, unpatched boot ramdisk containing only /init -> /system/bin/init."""
    target = b'/system/bin/init'
    entries = {
        'init': ([300024, 0o120750, 0, 0, 1, 0, len(target), 0, 0, 0, 0, 0, 0], target),
        'TRAILER!!!': ([0, 0, 0, 0, 1, 0, 0, 0, 0, 0, 0, 0, 0], b''),
    }
    return sp.check_output(['gzip', '-9', '-n', '-c'], input=cpio(entries))


def main() -> None:
    ap = argparse.ArgumentParser()
    ap.add_argument('--repo', required=True)
    ap.add_argument('--kernel', required=True)
    ap.add_argument('--dtb', required=True)
    ap.add_argument('--modules-dir', required=True)
    ap.add_argument('--work-dir', required=True)
    ap.add_argument('--out-dir', required=True)
    args = ap.parse_args()

    repo = Path(args.repo).resolve()
    tools = repo / 'tools'
    aosp = tools / 'aosp'
    prebuilt = repo / 'prebuilt'
    mk = aosp / 'mkbootimg.py'
    unmk = aosp / 'unpack_bootimg.py'
    avb = aosp / 'avbtool.py'
    key = prebuilt / 'testkey_rsa2048.pem'
    kept_vb = prebuilt / 'vbmeta_kept_descriptors.img'

    sys.path.insert(0, str(tools))
    from c4_layout import check_layout

    work = Path(args.work_dir).resolve()
    work.mkdir(parents=True, exist_ok=True)
    out = Path(args.out_dir).resolve()
    out.mkdir(parents=True, exist_ok=True)

    kernel_p = Path(args.kernel).resolve()
    dtb_p = Path(args.dtb).resolve()
    mod_dir = Path(args.modules_dir).resolve()

    assert dtb_p.read_bytes()[:4] == b'\xd7\xb7\xab\x1e', 'DTB must carry DTBO table header'

    # 1. Boot ramdisk
    boot_rd = work / 'ramdisk'
    boot_rd.write_bytes(build_vanilla_boot_ramdisk())

    # 2. Vendor ramdisk (skeleton + 70 freshly built modules + dep/alias/load metadata)
    normal_load = (tools / 'modules.load').read_text().splitlines()
    recovery_load = (tools / 'modules.load.recovery').read_text().splitlines()
    assert len(normal_load) == len(set(normal_load)) == 68
    assert len(recovery_load) == len(set(recovery_load)) == 36
    ko_map, dep_blob, alias_blob, softdep_blob = build_module_metadata(mod_dir, normal_load, recovery_load)

    v_entries = dict(records(sp.check_output(['zstd', '-qdc', str(prebuilt / 'vendor_ramdisk_skeleton.cpio.zst')])))
    vt = v_entries.pop('TRAILER!!!')
    ino = max(f[0] for f, _ in v_entries.values())

    def add_vfile(rel_path: str, body: bytes):
        nonlocal ino
        ino += 1
        v_entries[rel_path] = ([ino, 0o100644, 0, 0, 1, 0, len(body), 0, 0, 0, 0, 0, 0], body)

    for name in sorted(ko_map):
        add_vfile(f'lib/modules/{name}', ko_map[name].read_bytes())
    add_vfile('lib/modules/modules.alias', alias_blob)
    add_vfile('lib/modules/modules.dep', dep_blob)
    add_vfile('lib/modules/modules.load', ('\n'.join(normal_load) + '\n').encode())
    add_vfile('lib/modules/modules.load.recovery', ('\n'.join(recovery_load) + '\n').encode())
    add_vfile('lib/modules/modules.softdep', softdep_blob)
    v_entries['TRAILER!!!'] = vt

    v_raw = cpio(v_entries)
    v_zst = sp.check_output(
        ['zstd', '-q', '--ultra', '-22', '-T0', '-c', '--stream-size=' + str(len(v_raw))],
        input=v_raw,
    )
    vendor_rd = work / 'vendor_ramdisk'
    vendor_rd.write_bytes(v_zst)

    # 3. Pack boot_a.img and vendor_boot_a.img (header v3)
    boot_img = out / 'boot_a.img'
    vboot_img = out / 'vendor_boot_a.img'
    vbmeta_img = out / 'vbmeta_a.img'

    run(
        'python3', mk,
        '--header_version', '3',
        '--kernel', kernel_p,
        '--ramdisk', boot_rd,
        '--os_version', OS_VERSION,
        '--os_patch_level', OS_PATCH_LEVEL,
        '--cmdline', BOOT_CMDLINE,
        '--output', boot_img,
        '--dtb', dtb_p,
        '--base', '0x00000000',
        '--kernel_offset', '0x40080000',
        '--ramdisk_offset', '0x51b00000',
        '--tags_offset', '0x47880000',
        '--dtb_offset', '0x47880000',
        '--pagesize', '4096',
        '--vendor_cmdline', VENDOR_CMDLINE,
        '--board', '',
        '--vendor_ramdisk', vendor_rd,
        '--vendor_boot', vboot_img,
    )

    boot_room = BOOT_SIZE - 69632 - boot_img.stat().st_size
    vboot_room = VBOOT_SIZE - 69632 - vboot_img.stat().st_size
    assert boot_room > 0 and vboot_room > 0, (boot_room, vboot_room)

    # 4. AVB-sign boot_a.img and vendor_boot_a.img
    run('python3', avb, 'add_hash_footer', '--image', boot_img,
        '--partition_name', 'boot', '--partition_size', BOOT_SIZE,
        '--algorithm', 'SHA256_RSA2048', '--key', key, '--salt', sha(boot_img))
    run('python3', avb, 'add_hash_footer', '--image', vboot_img,
        '--partition_name', 'vendor_boot', '--partition_size', VBOOT_SIZE,
        '--algorithm', 'SHA256_RSA2048', '--key', key, '--salt', sha(vboot_img))

    # 5. Build vbmeta_a.img (8 MiB, flags=1, boot chain + vendor_boot + stock descriptors)
    pub = work / 'testkey.avbpubkey'
    run('python3', avb, 'extract_public_key', '--key', key, '--output', pub)
    run(
        'python3', avb, 'make_vbmeta_image',
        '--output', vbmeta_img,
        '--flags', '1',
        '--rollback_index', '0',
        '--algorithm', 'SHA256_RSA2048',
        '--key', key,
        '--chain_partition', f'boot:3:{pub}',
        '--include_descriptors_from_image', vboot_img,
        '--include_descriptors_from_image', kept_vb,
        '--padding_size', '4096',
    )
    vb_raw = vbmeta_img.read_bytes()
    assert len(vb_raw) < VBMETA_SIZE
    vbmeta_img.write_bytes(vb_raw + bytes(VBMETA_SIZE - len(vb_raw)))

    # 6. Full verification: AVB + memory layout + unpack & CPIO roundtrip
    for pname, pimg in (('boot', boot_img), ('vendor_boot', vboot_img)):
        link = work / f'{pname}.img'
        if link.exists() or link.is_symlink():
            link.unlink()
        link.symlink_to(pimg)
        run('python3', avb, 'verify_image', '--image', link, '--key', key)
        link.unlink()
    vb_info = run('python3', avb, 'info_image', '--image', vbmeta_img)
    assert 'Partition Name:        vendor_boot' in vb_info and 'Partition Name:          boot' in vb_info

    assert boot_img.stat().st_size == BOOT_SIZE
    assert vboot_img.stat().st_size == VBOOT_SIZE
    assert vbmeta_img.stat().st_size == VBMETA_SIZE

    v_hdr = vboot_img.read_bytes()
    assert v_hdr[:8] == b'VNDRBOOT' and v_hdr[-64:-60] == b'AVBf'
    vver, page, kaddr, raddr, vrs_hdr = struct.unpack_from('<5I', v_hdr, 8)
    tags, = struct.unpack_from('<I', v_hdr, 2076)
    vhdr_sz, ds_hdr, dtaddr = struct.unpack_from('<2IQ', v_hdr, 2096)
    assert vver == 3 and page == 4096 and vhdr_sz == 2112
    expected_dtb_off = 4096 + ((vrs_hdr + 4095) & ~4095)
    assert v_hdr[expected_dtb_off:expected_dtb_off + 4] == b'\xd7\xb7\xab\x1e'
    check_layout(kaddr, dtaddr, tags, raddr, ds_hdr, vrs_hdr + boot_rd.stat().st_size)

    ub = work / 'unpack_boot'
    uv = work / 'unpack_vendor'
    run('python3', unmk, '--boot_img', boot_img, '--out', ub)
    run('python3', unmk, '--boot_img', vboot_img, '--out', uv)
    assert sha(ub / 'kernel') == sha(kernel_p)
    assert sha(ub / 'ramdisk') == sha(boot_rd)
    assert sha(uv / 'dtb') == sha(dtb_p)
    assert sha(uv / 'vendor_ramdisk') == sha(vendor_rd)

    checked_b = dict(records(gzip.decompress((ub / 'ramdisk').read_bytes())))
    assert sorted(checked_b) == ['TRAILER!!!', 'init'] and checked_b['init'][1] == b'/system/bin/init', checked_b
    checked_v = dict(records(sp.check_output(['zstd', '-qdc', str(uv / 'vendor_ramdisk')])))
    assert set(checked_v) == set(v_entries) and cpio(checked_v) == v_raw

    report = {
        'boot_a.img': sha(boot_img),
        'vendor_boot_a.img': sha(vboot_img),
        'vbmeta_a.img': sha(vbmeta_img),
        'kernel_sha256': sha(kernel_p),
        'dtb_sha256': sha(dtb_p),
        'kernel_bytes': kernel_p.stat().st_size,
        'boot_ramdisk_bytes': boot_rd.stat().st_size,
        'vendor_ramdisk_bytes': vendor_rd.stat().st_size,
        'dtb_bytes': dtb_p.stat().st_size,
        'boot_room': boot_room,
        'vendor_boot_room': vboot_room,
        'total_modules': len(ko_map),
        'normal_modules': len(normal_load),
        'recovery_modules': len(recovery_load),
        'vendor_cpio_entries': len(v_entries),
    }
    (out / 'build-report.json').write_text(json.dumps(report, indent=2) + '\n')
    sums = ''.join(f"{report[n]}  {n}\n" for n in ('boot_a.img', 'vendor_boot_a.img', 'vbmeta_a.img'))
    (out / 'SHA256SUMS.txt').write_text(sums)
    print('PASS image pack + AVB verify + layout check:')
    print(sums, end='')


if __name__ == '__main__':
    main()
