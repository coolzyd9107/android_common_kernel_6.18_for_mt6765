#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""Build a verified read-only vendor-only EROFS overlay image for KeenPlus C4 (R112):
 1. /vendor/lib64/hw/hwcomposer.mt6765.so (C4 display HWC)
 2. /vendor/etc/default_volume_tables.xml (Balanced loudness curves for Speaker, 3.5mm Headphones & Bluetooth A2DP)
 3. /vendor/etc/audio_param/AudioParamOptions.xml (Enable MTK_BESLOUDNESS_RUN_WITH_HAL=yes for GSI BesLoudness DRC)
 4. /vendor/etc/audio_param/AudioParamOptions_vext.xml (Enable MTK_BESLOUDNESS_RUN_WITH_HAL=yes)
 5. /vendor/build.prop (56 Hz SurfaceFlinger phase offsets, GE8320 blur relief, 2.6 GiB LMKD PSI tuning, disable dead VoLTE/IMS)
 6. /vendor/etc/init/hw/init.mt6762.rc & init.mt6765.rc (BIG-core isolation, uclamp top-app/fg/bg/dex2oat, MGLRU+watermark+eMMC I/O tuning)
 7. /vendor/etc/fstab.enableswap (75% LZ4 ZRAM = ~2.0 GiB swap headroom)
 8. /vendor/etc/init/init.wfca.rc (Disable crash-looping Wi-Fi Calling daemon on modemless MP4)
 9. /vendor/etc/init/init.vtservice_hidl.rc (Disable dead VoLTE video-telephony daemon)
10. /vendor/etc/init/init.volte_md_status.rc (Disable dead VoLTE modem status daemon)
No GSI or system binary is an input.
"""
import hashlib, json, os, re, subprocess as sp, sys
from pathlib import Path

assert __debug__ and os.environ['WSL_DISTRO_NAME'] == 'C4-Work'
os.chdir(Path(__file__).resolve().parent)
d = Path(sys.argv[1])
assert str(d) in ('c4', 'emulator')
d.mkdir()
base = Path.home() / 'gki-6.18-c4'
tools = base / 'c4-graphics/init/tool/usr/bin'
vimg = base / 'normal-notes/vendor.offline.img'
sha = lambda b: hashlib.sha256(b).hexdigest()


def read_stock(rel: str) -> bytes:
    return sp.check_output(['debugfs', '-R', 'cat /' + rel, vimg], stderr=sp.DEVNULL)


def tune_volume_tables(raw: bytes) -> bytes:
    txt = raw.decode('utf-8')
    replacements = [
        (
            '''    <reference name="DEFAULT_SYSTEM_VOLUME_CURVE">
    <!-- Default System reference Volume Curve -->
        <point>1,-2400</point>
        <point>33,-1800</point>
        <point>66,-1200</point>
        <point>100,-600</point>
    </reference>''',
            '''    <reference name="DEFAULT_SYSTEM_VOLUME_CURVE">
    <!-- Default System reference Volume Curve -->
        <point>1,-2000</point>
        <point>33,-1300</point>
        <point>66,-600</point>
        <point>100,0</point>
    </reference>'''
        ),
        (
            '''    <reference name="DEFAULT_MEDIA_VOLUME_CURVE">
    <!-- Default Media reference Volume Curve -->
        <point>1,-5800</point>
        <point>20,-4000</point>
        <point>60,-1700</point>
        <point>100,0</point>
    </reference>''',
            '''    <reference name="DEFAULT_MEDIA_VOLUME_CURVE">
    <!-- Default Media reference Volume Curve -->
        <point>1,-3200</point>
        <point>20,-1800</point>
        <point>60,-600</point>
        <point>100,0</point>
    </reference>'''
        ),
        (
            '''    <reference name="DEFAULT_DEVICE_CATEGORY_HEADSET_VOLUME_CURVE">
    <!--Default Volume Curve -->
        <point>1,-4950</point>
        <point>33,-3350</point>
        <point>66,-1700</point>
        <point>100,0</point>
    </reference>''',
            '''    <reference name="DEFAULT_DEVICE_CATEGORY_HEADSET_VOLUME_CURVE">
    <!--Default Volume Curve -->
        <point>1,-3200</point>
        <point>33,-1600</point>
        <point>66,-600</point>
        <point>100,0</point>
    </reference>'''
        ),
        (
            '''    <reference name="DEFAULT_DEVICE_CATEGORY_SPEAKER_VOLUME_CURVE">
    <!-- Default is Speaker Media Volume Curve -->
        <point>1,-5800</point>
        <point>20,-4000</point>
        <point>60,-1700</point>
        <point>100,0</point>
    </reference>''',
            '''    <reference name="DEFAULT_DEVICE_CATEGORY_SPEAKER_VOLUME_CURVE">
    <!-- Default is Speaker Media Volume Curve -->
        <point>1,-3200</point>
        <point>20,-1800</point>
        <point>60,-600</point>
        <point>100,0</point>
    </reference>'''
        ),
        (
            '''    <reference name="DEFAULT_DEVICE_CATEGORY_EARPIECE_VOLUME_CURVE">
    <!--Default Volume Curve -->
        <point>1,-4950</point>
        <point>33,-3350</point>
        <point>66,-1700</point>
        <point>100,0</point>
    </reference>''',
            '''    <reference name="DEFAULT_DEVICE_CATEGORY_EARPIECE_VOLUME_CURVE">
    <!--Default Volume Curve -->
        <point>1,-3200</point>
        <point>33,-1600</point>
        <point>66,-600</point>
        <point>100,0</point>
    </reference>'''
        ),
        (
            '''    <reference name="DEFAULT_DEVICE_CATEGORY_EXT_MEDIA_VOLUME_CURVE">
    <!-- Default is Ext Media System Volume Curve -->
        <point>1,-5800</point>
        <point>20,-4000</point>
        <point>60,-2100</point>
        <point>100,-1000</point>
    </reference>''',
            '''    <reference name="DEFAULT_DEVICE_CATEGORY_EXT_MEDIA_VOLUME_CURVE">
    <!-- Default is Ext Media System Volume Curve -->
        <point>1,-3200</point>
        <point>20,-1800</point>
        <point>60,-600</point>
        <point>100,0</point>
    </reference>'''
        ),
        (
            '''    <reference name="DEFAULT_NON_MUTABLE_VOLUME_CURVE">
    <!-- Default non-mutable reference Volume Curve -->
    <!--        based on DEFAULT_MEDIA_VOLUME_CURVE -->
        <point>0,-5800</point>
        <point>20,-4000</point>
        <point>60,-1700</point>
        <point>100,0</point>
    </reference>''',
            '''    <reference name="DEFAULT_NON_MUTABLE_VOLUME_CURVE">
    <!-- Default non-mutable reference Volume Curve -->
    <!--        based on DEFAULT_MEDIA_VOLUME_CURVE -->
        <point>0,-3200</point>
        <point>20,-1800</point>
        <point>60,-600</point>
        <point>100,0</point>
    </reference>'''
        ),
        (
            '''    <reference name="DEFAULT_NON_MUTABLE_HEADSET_VOLUME_CURVE">
    <!--Default non-mutable Volume Curve for headset -->
    <!--    based on DEFAULT_DEVICE_CATEGORY_HEADSET_VOLUME_CURVE -->
        <point>0,-4950</point>
        <point>33,-3350</point>
        <point>66,-1700</point>
        <point>100,0</point>
    </reference>''',
            '''    <reference name="DEFAULT_NON_MUTABLE_HEADSET_VOLUME_CURVE">
    <!--Default non-mutable Volume Curve for headset -->
    <!--    based on DEFAULT_DEVICE_CATEGORY_HEADSET_VOLUME_CURVE -->
        <point>0,-3200</point>
        <point>33,-1600</point>
        <point>66,-600</point>
        <point>100,0</point>
    </reference>'''
        ),
        (
            '''    <reference name="DEFAULT_NON_MUTABLE_SPEAKER_VOLUME_CURVE">
    <!-- Default non-mutable Speaker Volume Curve -->
    <!--    based on DEFAULT_DEVICE_CATEGORY_SPEAKER_VOLUME_CURVE -->
        <point>0,-5800</point>
        <point>20,-4000</point>
        <point>60,-1700</point>
        <point>100,0</point>
    </reference>''',
            '''    <reference name="DEFAULT_NON_MUTABLE_SPEAKER_VOLUME_CURVE">
    <!-- Default non-mutable Speaker Volume Curve -->
    <!--    based on DEFAULT_DEVICE_CATEGORY_SPEAKER_VOLUME_CURVE -->
        <point>0,-3200</point>
        <point>20,-1800</point>
        <point>60,-600</point>
        <point>100,0</point>
    </reference>'''
        ),
        (
            '''    <reference name="DEFAULT_NON_MUTABLE_EARPIECE_VOLUME_CURVE">
    <!--Default non-mutable Volume Curve -->
    <!--    based on DEFAULT_DEVICE_CATEGORY_EARPIECE_VOLUME_CURVE -->
        <point>0,-4950</point>
        <point>33,-3350</point>
        <point>66,-1700</point>
        <point>100,0</point>
    </reference>''',
            '''    <reference name="DEFAULT_NON_MUTABLE_EARPIECE_VOLUME_CURVE">
    <!--Default non-mutable Volume Curve -->
    <!--    based on DEFAULT_DEVICE_CATEGORY_EARPIECE_VOLUME_CURVE -->
        <point>0,-3200</point>
        <point>33,-1600</point>
        <point>66,-600</point>
        <point>100,0</point>
    </reference>'''
        ),
        (
            '''    <reference name="DEFAULT_NON_MUTABLE_EXT_VOLUME_CURVE">
    <!-- Default non-mutable Ext Media System Volume Curve -->
    <!--     based on DEFAULT_DEVICE_CATEGORY_EXT_MEDIA_VOLUME_CURVE -->
        <point>0,-5800</point>
        <point>20,-4000</point>
        <point>60,-2100</point>
        <point>100,-1000</point>
    </reference>''',
            '''    <reference name="DEFAULT_NON_MUTABLE_EXT_VOLUME_CURVE">
    <!-- Default non-mutable Ext Media System Volume Curve -->
    <!--     based on DEFAULT_DEVICE_CATEGORY_EXT_MEDIA_VOLUME_CURVE -->
        <point>0,-3200</point>
        <point>20,-1800</point>
        <point>60,-600</point>
        <point>100,0</point>
    </reference>'''
        ),
    ]
    for old_s, new_s in replacements:
        assert txt.count(old_s) == 1, old_s[:80]
        txt = txt.replace(old_s, new_s, 1)
    return txt.encode('utf-8')


def enable_hal_besloudness(raw: bytes) -> bytes:
    txt = raw.decode('utf-8')
    old_s = '<Param name="MTK_BESLOUDNESS_RUN_WITH_HAL" value="no" />'
    new_s = '<Param name="MTK_BESLOUDNESS_RUN_WITH_HAL" value="yes" />'
    assert txt.count(old_s) == 1
    return txt.replace(old_s, new_s, 1).encode('utf-8')


def tune_vendor_build_prop(raw: bytes) -> bytes:
    txt = raw.decode('utf-8')
    exact_subs = [
        # 56 Hz (17.86 ms) SurfaceFlinger phase offsets: cut 47.6ms -> ~22ms latency
        ('debug.sf.late.sf.duration=27600000', 'debug.sf.late.sf.duration=11500000'),
        ('debug.sf.late.app.duration=20000000', 'debug.sf.late.app.duration=14000000'),
        ('debug.sf.early.sf.duration=27600000', 'debug.sf.early.sf.duration=11500000'),
        ('debug.sf.early.app.duration=20000000', 'debug.sf.early.app.duration=14000000'),
        ('debug.sf.earlyGl.sf.duration=27600000', 'debug.sf.earlyGl.sf.duration=12500000'),
        ('debug.sf.earlyGl.app.duration=20000000', 'debug.sf.earlyGl.app.duration=14000000'),
        # 2.57 GiB RAM LMKD tuning: prevent direct-reclaim UI freezes (allocstalls)
        ('ro.lmk.psi_complete_stall_ms=150', 'ro.lmk.psi_complete_stall_ms=100'),
        ('ro.lmk.swap_free_low_percentage=20', 'ro.lmk.swap_free_low_percentage=25'),
        ('ro.lmk.downgrade_pressure=60', 'ro.lmk.downgrade_pressure=50'),
        # Disable dead cellular/VoLTE/IMS stack on modemless MP4
        ('persist.vendor.mims_support=2', 'persist.vendor.mims_support=0'),
        ('ro.vendor.md_auto_setup_ims=1', 'ro.vendor.md_auto_setup_ims=0'),
        ('persist.vendor.ims_support=1', 'persist.vendor.ims_support=0'),
        ('persist.vendor.mtk_dynamic_ims_switch=1', 'persist.vendor.mtk_dynamic_ims_switch=0'),
        ('persist.vendor.volte_support=1', 'persist.vendor.volte_support=0'),
        ('persist.vendor.mtk.volte.enable=1', 'persist.vendor.mtk.volte.enable=0'),
        ('persist.vendor.mtk_ct_volte_support=3', 'persist.vendor.mtk_ct_volte_support=0'),
        ('persist.vendor.mtk_wfc_support=1', 'persist.vendor.mtk_wfc_support=0'),
    ]
    for old_s, new_s in exact_subs:
        assert txt.count(old_s) == 1, f'build.prop anchor not unique: {old_s}'
        txt = txt.replace(old_s, new_s, 1)

    extra = (
        '\n# KeenPlus C4 GKI 6.18 performance & low-latency tuning\n'
        'debug.sf.enable_gl_backpressure=0\n'
        'ro.sf.blurs_are_expensive=1\n'
        'ro.surface_flinger.supports_background_blur=0\n'
        'ro.lmk.use_psi=true\n'
        'ro.lmk.psi_partial_stall_ms=70\n'
        'ro.lmk.thrashing_limit=50\n'
        'ro.lmk.thrashing_limit_decay=25\n'
        'ro.lmk.kill_heaviest_task=true\n'
    )
    return (txt.rstrip('\n') + extra).encode('utf-8')


def tune_init_mt6765_rc(raw: bytes) -> bytes:
    txt = raw.decode('utf-8')
    # 1. Keep system-background & restricted off BIG cores (cpu0-3) so GMS/statsd/dexopt cannot starve UI
    old_cpuset = '    write /dev/cpuset/system-background/cpus 2-7'
    new_cpuset = (
        '    write /dev/cpuset/system-background/cpus 4-7\n'
        '    write /dev/cpuset/restricted/cpus 4-7\n'
        '    write /dev/cpuctl/top-app/cpu.uclamp.min 25\n'
        '    write /dev/cpuctl/top-app/cpu.uclamp.latency_sensitive 1\n'
        '    write /dev/cpuctl/top-app/cpu.shares 2048\n'
        '    write /dev/cpuctl/foreground/cpu.uclamp.latency_sensitive 1\n'
        '    write /dev/cpuctl/foreground/cpu.shares 1536\n'
        '    write /dev/cpuctl/foreground_window/cpu.uclamp.latency_sensitive 1\n'
        '    write /dev/cpuctl/foreground_window/cpu.shares 1536\n'
        '    write /dev/cpuctl/background/cpu.uclamp.max 40\n'
        '    write /dev/cpuctl/background/cpu.shares 256\n'
        '    write /dev/cpuctl/system-background/cpu.uclamp.max 50\n'
        '    write /dev/cpuctl/system-background/cpu.shares 512\n'
        '    write /dev/cpuctl/dex2oat/cpu.uclamp.max 50\n'
        '    write /dev/cpuctl/dex2oat/cpu.shares 256'
    )
    assert txt.count(old_cpuset) == 1
    txt = txt.replace(old_cpuset, new_cpuset, 1)

    # 2. Boot-completed VM / MGLRU / eMMC I/O / cpuset / uclamp reinforcement
    old_boot_done = (
        'on property:sys.boot_completed=1\n'
        '    write /sys/block/mmcblk0/queue/iostats 1\n'
        '    write /sys/block/mmcblk0/queue/read_ahead_kb 512'
    )
    new_boot_done = (
        'on property:sys.boot_completed=1\n'
        '    write /sys/block/mmcblk0/queue/iostats 0\n'
        '    write /sys/block/mmcblk0/queue/read_ahead_kb 128\n'
        '    write /sys/kernel/mm/lru_gen/enabled 7\n'
        '    write /sys/kernel/mm/lru_gen/min_ttl_ms 1000\n'
        '    write /proc/sys/vm/watermark_scale_factor 125\n'
        '    write /dev/cpuset/system-background/cpus 4-7\n'
        '    write /dev/cpuset/restricted/cpus 4-7\n'
        '    write /dev/cpuctl/top-app/cpu.uclamp.min 25\n'
        '    write /dev/cpuctl/top-app/cpu.uclamp.latency_sensitive 1\n'
        '    write /dev/cpuctl/top-app/cpu.shares 2048\n'
        '    write /dev/cpuctl/foreground/cpu.uclamp.latency_sensitive 1\n'
        '    write /dev/cpuctl/foreground/cpu.shares 1536\n'
        '    write /dev/cpuctl/foreground_window/cpu.uclamp.latency_sensitive 1\n'
        '    write /dev/cpuctl/foreground_window/cpu.shares 1536\n'
        '    write /dev/cpuctl/background/cpu.uclamp.max 40\n'
        '    write /dev/cpuctl/background/cpu.shares 256\n'
        '    write /dev/cpuctl/system-background/cpu.uclamp.max 50\n'
        '    write /dev/cpuctl/system-background/cpu.shares 512\n'
        '    write /dev/cpuctl/dex2oat/cpu.uclamp.max 50\n'
        '    write /dev/cpuctl/dex2oat/cpu.shares 256'
    )
    assert txt.count(old_boot_done) == 1
    txt = txt.replace(old_boot_done, new_boot_done, 1)
    return txt.encode('utf-8')


def tune_fstab_enableswap(raw: bytes) -> bytes:
    txt = raw.decode('utf-8')
    old_s = 'zramsize=55%'
    assert txt.count(old_s) == 1
    return txt.replace(old_s, 'zramsize=75%', 1).encode('utf-8')


def disable_service_rc(raw: bytes, svc_line: str) -> bytes:
    txt = raw.decode('utf-8')
    assert txt.count(svc_line) == 1, svc_line
    # Remove any `on init` restart trigger if present (e.g. init.volte_md_status.rc)
    txt = re.sub(r'on init\n\s+restart volte_md_status\n', '', txt)
    if '\n    disabled\n' not in txt:
        txt = txt.replace(svc_line + '\n', svc_line + '\n    disabled\n', 1)
    return txt.encode('utf-8')


hwc_name = 'lib64/hw/hwcomposer.mt6765.so'
vol_name = 'etc/default_volume_tables.xml'
opt_name = 'etc/audio_param/AudioParamOptions.xml'
vext_name = 'etc/audio_param/AudioParamOptions_vext.xml'
bprop_name = 'build.prop'
init62_name = 'etc/init/hw/init.mt6762.rc'
initrc_name = 'etc/init/hw/init.mt6765.rc'
swap_name = 'etc/fstab.enableswap'
wfca_name = 'etc/init/init.wfca.rc'
vt_name = 'etc/init/init.vtservice_hidl.rc'
vmd_name = 'etc/init/init.volte_md_status.rc'

hwc_new = (base / 'daily/r55hwc/first/out/hwcomposer.mt6765.so').read_bytes()
assert sha(hwc_new) == '668161cea54d169bc9d3855317af47b874f57239f92b3b3b73f95656dad29b91'
hwc_stock = read_stock(hwc_name)
assert sha(hwc_stock) == '018ba468b4926b6795df94cc2762cf94718a02afb7bba7fcb09fc457a5680b16'
assert all(b[:5] == b'\x7fELF\x02' for b in (hwc_new, hwc_stock))

vol_stock = read_stock(vol_name)
assert sha(vol_stock) == '700b3e3979801bc09875e948bfae489d4c488e8b17911e8dcc2eebbfd17bb4ec'
vol_new = tune_volume_tables(vol_stock)

opt_stock = read_stock(opt_name)
assert sha(opt_stock) == '48dcf27ed6d6d902e3ee18045a72a92e71db6bf4d59443a5140f2e4620d00160'
opt_new = enable_hal_besloudness(opt_stock)

vext_stock = read_stock(vext_name)
assert sha(vext_stock) == 'bd5cfef3802f0590891641ec7a4e1d6ec0fb0f42f9446330cc7c3e0a90a8f64c'
vext_new = enable_hal_besloudness(vext_stock)

bprop_stock = read_stock(bprop_name)
assert sha(bprop_stock) == '81013a927f2fd21a8c3dac61029e4ac0bab2791bffc2f819d25a6cc98a1ac9ad'
bprop_new = tune_vendor_build_prop(bprop_stock)

init62_stock = read_stock(init62_name)
assert sha(init62_stock) == '9fde02526096bda89206b0128165e3fb69b248364604071920e5e9c9716c3468'
init62_new = tune_init_mt6765_rc(init62_stock)

initrc_stock = read_stock(initrc_name)
assert sha(initrc_stock) == '9fde02526096bda89206b0128165e3fb69b248364604071920e5e9c9716c3468'
initrc_new = tune_init_mt6765_rc(initrc_stock)

swap_stock = read_stock(swap_name)
assert sha(swap_stock) == '96e2d5a4118da28fb04e00a15a275d452006da6c2e6cd1f6399ac8e4b5d1e038'
swap_new = tune_fstab_enableswap(swap_stock)

wfca_stock = read_stock(wfca_name)
assert sha(wfca_stock) == '067e7a2854b62e24d051d93aca32c67b8d891b7a18533b92a629e2702f61e660'
wfca_new = disable_service_rc(wfca_stock, 'service wfca /vendor/bin/wfca')

vt_stock = read_stock(vt_name)
assert sha(vt_stock) == '1af90b109d4f59545b04ad02a2876abdcef4e02bf4bded1d2ba113b4fdb675c1'
vt_new = disable_service_rc(vt_stock, 'service vtservice_hidl /vendor/bin/hw/vtservice_hidl')

vmd_stock = read_stock(vmd_name)
assert sha(vmd_stock) == '24f27f62f50194dca1a7989e07044f6f5a26bfbe19922521fbddb417c0dc95b5'
vmd_new = disable_service_rc(vmd_stock, 'service volte_md_status /system/vendor/bin/volte_md_status')

ENTRIES = [
    (hwc_name,   hwc_stock,    hwc_new,    'u:object_r:vendor_file:s0',         0o644),
    (vol_name,   vol_stock,    vol_new,    'u:object_r:vendor_configs_file:s0', 0o644),
    (opt_name,   opt_stock,    opt_new,    'u:object_r:vendor_configs_file:s0', 0o644),
    (vext_name,  vext_stock,   vext_new,   'u:object_r:vendor_configs_file:s0', 0o644),
    (bprop_name, bprop_stock,  bprop_new,  'u:object_r:vendor_file:s0',         0o600),
    (init62_name, init62_stock, init62_new, 'u:object_r:vendor_configs_file:s0', 0o644),
    (initrc_name, initrc_stock, initrc_new, 'u:object_r:vendor_configs_file:s0', 0o644),
    (swap_name,  swap_stock,   swap_new,   'u:object_r:vendor_configs_file:s0', 0o644),
    (wfca_name,  wfca_stock,   wfca_new,   'u:object_r:vendor_configs_file:s0', 0o644),
    (vt_name,    vt_stock,     vt_new,     'u:object_r:vendor_configs_file:s0', 0o644),
    (vmd_name,   vmd_stock,    vmd_new,    'u:object_r:vendor_configs_file:s0', 0o644),
]


def make(label, files, contexts_map, modes_map):
    folder = d / label
    for key, data in files.items():
        path = folder / key
        path.parent.mkdir(parents=True, exist_ok=True)
        path.write_bytes(data)
        path.chmod(modes_map[key])
    assert {str(f.relative_to(folder)) for f in folder.rglob('*') if f.is_file()} == set(files)
    fc = d / f'{label}.contexts'
    fc_lines = [
        '/.* u:object_r:vendor_file:s0',
        '/etc(/.*)? u:object_r:vendor_configs_file:s0',
    ]
    fc.write_text('\n'.join(fc_lines) + '\n')
    img = d / (label + '.erofs')
    sp.run([
        tools / 'mkfs.erofs', '--quiet', '-Enoinline_data', '--all-root', '-T', '1230768000',
        '-U', '424399af-b468-4275-aa29-c272691f50b6', '--file-contexts=' + str(fc), img, folder,
    ], check=True)
    sp.run([tools / 'fsck.erofs', img], check=True)
    raw = img.read_bytes()
    for rel, exp_ctx in contexts_map.items():
        out = sp.check_output([tools / 'dump.erofs', '--path=/' + rel, img], text=True, stderr=sp.STDOUT)
        exp_mode = f'{modes_map[rel]:04o}'
        assert re.search(rf'Uid: +0 +Gid: +0 +Access: +{exp_mode}/', out), (rel, exp_mode, out)
        assert files[rel] in raw and exp_ctx.encode() in raw, (rel, exp_ctx)
    return raw


emu = d.name == 'emulator'
if emu:
    fix_files = {name: stock for name, stock, _, _, _ in ENTRIES}
    fix_files['foreign'] = hwc_stock[:-1] + bytes([hwc_stock[-1] ^ 1])
    fix_ctx = {name: ctx for name, _, _, ctx, _ in ENTRIES}
    fix_ctx['foreign'] = 'u:object_r:vendor_file:s0'
    fix_modes = {name: mode for name, _, _, _, mode in ENTRIES}
    fix_modes['foreign'] = 0o644
    make('fixture', fix_files, fix_ctx, fix_modes)

img = make(
    'c4-display',
    {name: new for name, _, new, _, _ in ENTRIES},
    {name: ctx for name, _, _, ctx, _ in ENTRIES},
    {name: mode for name, _, _, _, mode in ENTRIES},
)


def digest(b):
    return '{' + ','.join(map(str, hashlib.sha256(b).digest())) + '}'


prefix = '/dev/c4-fixture/' if emu else '/vendor/'
with (d / 'manifest.h').open('w') as h:
    print(f'static constexpr size_t kImageLen = {len(img)};', file=h)
    print(f'static constexpr unsigned char kImageSHA[32] = {digest(img)};', file=h)
    print('struct Item {const char* path;size_t len;unsigned char sha[32];gid_t group;};', file=h)
    print('struct Pair {const char *src,*dest;mode_t mode;};', file=h)
    print('struct Entry {Item old_f, new_f, staged; Pair mnt;};', file=h)
    print(f'static constexpr size_t kEntryCount = {len(ENTRIES)};', file=h)
    print('static constexpr Entry kEntries[kEntryCount] = {', file=h)
    for name, stock, new, _, mode in ENTRIES:
        dest = prefix + name
        src = '/dev/c4-display/' + name
        print('  {', file=h)
        print(f'    {{"{dest}",{len(stock)},{digest(stock)},0}},', file=h)
        print(f'    {{"{dest}",{len(new)},{digest(new)},0}},', file=h)
        print(f'    {{"{src}",{len(new)},{digest(new)},0}},', file=h)
        print(f'    {{"{src}","{dest}",0{mode:o}}},', file=h)
        print('  },', file=h)
    print('};', file=h)

out = {
    'original': {name: sha(stock) for name, stock, _, _, _ in ENTRIES},
    'new': {name: sha(new) for name, _, new, _, _ in ENTRIES},
    'mounts': [name for name, _, _, _, _ in ENTRIES],
    'erofs': sha(img),
}
(d / 'files.json').write_text(json.dumps(out, indent=2) + '\n')
print('Erofs', len(img), sha(img))
