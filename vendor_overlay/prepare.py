#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""Build a verified read-only vendor-only EROFS overlay image for KeenPlus C4:
1. /vendor/lib64/hw/hwcomposer.mt6765.so (C4 display HWC)
2. /vendor/etc/default_volume_tables.xml (Balanced loudness curves for Speaker, 3.5mm Headphones & Bluetooth A2DP)
3. /vendor/etc/audio_param/AudioParamOptions.xml (Enable MTK_BESLOUDNESS_RUN_WITH_HAL=yes for GSI BesLoudness DRC)
4. /vendor/etc/audio_param/AudioParamOptions_vext.xml (Enable MTK_BESLOUDNESS_RUN_WITH_HAL=yes)
No GSI, system binary, or init rc is an input.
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


hwc_name = 'lib64/hw/hwcomposer.mt6765.so'
vol_name = 'etc/default_volume_tables.xml'
opt_name = 'etc/audio_param/AudioParamOptions.xml'
vext_name = 'etc/audio_param/AudioParamOptions_vext.xml'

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

ENTRIES = [
    (hwc_name, hwc_stock, hwc_new, 'u:object_r:vendor_file:s0'),
    (vol_name, vol_stock, vol_new, 'u:object_r:vendor_configs_file:s0'),
    (opt_name, opt_stock, opt_new, 'u:object_r:vendor_configs_file:s0'),
    (vext_name, vext_stock, vext_new, 'u:object_r:vendor_configs_file:s0'),
]


def make(label, files, contexts_map):
    folder = d / label
    for key, data in files.items():
        path = folder / key
        path.parent.mkdir(parents=True, exist_ok=True)
        path.write_bytes(data)
        path.chmod(0o644)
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
        assert re.search(r'Uid: +0 +Gid: +0 +Access: +0644/', out), (rel, out)
        assert files[rel] in raw and exp_ctx.encode() in raw, (rel, exp_ctx)
    return raw


emu = d.name == 'emulator'
if emu:
    fix_files = {name: stock for name, stock, _, _ in ENTRIES}
    fix_files['foreign'] = hwc_stock[:-1] + bytes([hwc_stock[-1] ^ 1])
    fix_ctx = {name: ctx for name, _, _, ctx in ENTRIES}
    fix_ctx['foreign'] = 'u:object_r:vendor_file:s0'
    make('fixture', fix_files, fix_ctx)

img = make(
    'c4-display',
    {name: new for name, _, new, _ in ENTRIES},
    {name: ctx for name, _, _, ctx in ENTRIES},
)


def digest(b):
    return '{' + ','.join(map(str, hashlib.sha256(b).digest())) + '}'


prefix = '/dev/c4-fixture/' if emu else '/vendor/'
with (d / 'manifest.h').open('w') as h:
    print(f'static constexpr size_t kImageLen = {len(img)};', file=h)
    print(f'static constexpr unsigned char kImageSHA[32] = {digest(img)};', file=h)
    print('struct Item {const char* path;size_t len;unsigned char sha[32];gid_t group;};', file=h)
    print('struct Pair {const char *src,*dest;};', file=h)
    print('struct Entry {Item old_f, new_f, staged; Pair mnt;};', file=h)
    print(f'static constexpr size_t kEntryCount = {len(ENTRIES)};', file=h)
    print('static constexpr Entry kEntries[kEntryCount] = {', file=h)
    for name, stock, new, _ in ENTRIES:
        dest = prefix + name
        src = '/dev/c4-display/' + name
        print('  {', file=h)
        print(f'    {{"{dest}",{len(stock)},{digest(stock)},0}},', file=h)
        print(f'    {{"{dest}",{len(new)},{digest(new)},0}},', file=h)
        print(f'    {{"{src}",{len(new)},{digest(new)},0}},', file=h)
        print(f'    {{"{src}","{dest}"}},', file=h)
        print('  },', file=h)
    print('};', file=h)

out = {
    'original': {name: sha(stock) for name, stock, _, _ in ENTRIES},
    'new': {name: sha(new) for name, _, new, _ in ENTRIES},
    'mounts': [name for name, _, _, _ in ENTRIES],
    'erofs': sha(img),
}
(d / 'files.json').write_text(json.dumps(out, indent=2) + '\n')
print('Erofs', len(img), sha(img))
