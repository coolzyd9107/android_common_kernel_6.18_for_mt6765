#!/usr/bin/env bash
# SPDX-License-Identifier: Apache-2.0
# Complete self-contained build script for KeenPlus C4 (MT6762/MT6765) Android 17 GKI 6.18 (KMI 6).
# Simultaneously builds and AVB-signs boot_a.img, vendor_boot_a.img, and vbmeta_a.img.
set -euo pipefail

REPO_ROOT="$(cd "$(dirname "$0")" && pwd)"
source "$REPO_ROOT/device.env"

GKI_ROOT="${GKI_ROOT:?Set GKI_ROOT to prepared GKI workspace (dist/, common/, out/, clang/, rust/, ct/)}"
OUT_DIR="${OUT_DIR:-$REPO_ROOT/out}"
JOBS="${JOBS:-$(nproc)}"

DIST="$GKI_ROOT/dist"
ACK="$GKI_ROOT/common"
KDIR="$GKI_ROOT/out"

export ARCH=arm64
export LLVM=1
export PATH="$GKI_ROOT/clang/$CLANG_VERSION/bin:$GKI_ROOT/rust/$RUST_VERSION/bin:$GKI_ROOT/ct/linux-x86/bin:$PATH"
export LIBCLANG_PATH="$GKI_ROOT/clang/$CLANG_VERSION/lib"
export KBUILD_GENDWARFKSYMS_STABLE=1

for req in "$DIST/Image" "$DIST/vmlinux.symvers" "$DIST/abi_symbollist.raw" "$DIST/kernel.release" "$KDIR/.config" "$KDIR/Module.symvers" "$KDIR/protected_module_names_list"; do
    test -s "$req" || { echo "ERROR: missing required GKI input: $req" >&2; exit 1; }
done

WORK="$(mktemp -d "${TMPDIR:-/tmp}/c4-build.XXXXXXXX")"
trap 'rm -rf "$WORK"' EXIT
MOD_OUT="$WORK/modules"
mkdir -p "$MOD_OUT" "$OUT_DIR"

echo "=== [1/5] Building ARM64 Zstd GKI kernel boot wrapper ==="
(
    stub="$WORK/boot_stub"
    cp -a "$REPO_ROOT/boot_stub" "$stub"
    cd "$stub"
    echo "$GKI_IMAGE_SHA256  $DIST/Image" | sha256sum --quiet -c -
    cc -O3 -Wall -Wextra -Werror filter.c -o filter
    ./filter encode < "$DIST/Image" > filtered
    ./filter decode < filtered | cmp - "$DIST/Image"
    zstd --ultra -22 -T0 -c filtered > Image.zst
    zstd -dc Image.zst | ./filter decode | cmp - "$DIST/Image"
    mkdir -p out
    cat > out/decoder.c <<'SRC'
#define ZSTD_DISABLE_ASM 1
#include "common/debug.c"
#include "common/entropy_common.c"
#include "common/error_private.c"
#include "common/fse_decompress.c"
#include "common/zstd_common.c"
#include "decompress/huf_decompress.c"
#include "decompress/zstd_ddict.c"
#include "decompress/zstd_decompress.c"
#include "decompress/zstd_decompress_block.c"
SRC
    clang --target=aarch64-none-elf -c head.S -o out/head.o
    flags=(
        --target=aarch64-none-elf -std=gnu11 -O2 -ffreestanding -fno-builtin
        -fno-stack-protector -mgeneral-regs-only -mstrict-align -mno-outline-atomics
        -ffunction-sections -fdata-sections -D__KERNEL__
        -DKBUILD_MODNAME=\"c4test\" -DKBUILD_MODFILE=\"c4test\"
        -I"$ACK/arch/arm64/include" -I"$KDIR/arch/arm64/include/generated"
        -I"$ACK/include" -I"$KDIR/include"
        -I"$ACK/arch/arm64/include/uapi" -I"$KDIR/arch/arm64/include/generated/uapi"
        -I"$ACK/include/uapi" -I"$KDIR/include/generated/uapi"
        -include "$ACK/include/linux/compiler-version.h"
        -include "$ACK/include/linux/kconfig.h"
        -include "$ACK/include/linux/compiler_types.h"
        -I"$ACK/lib/zstd"
    )
    for src in boot.c out/decoder.c "$ACK/lib/xxhash.c"; do
        clang "${flags[@]}" -c "$src" -o "out/$(basename "$src").o"
    done
    ld.lld --gc-sections -T layout.ld -Map=out/entry.map -o out/entry.elf \
        out/head.o out/{boot,decoder,xxhash}.c.o
    llvm-objcopy -O binary out/entry.elf out/payload
    gzip -n -9 -c out/payload > "$WORK/kernel"
    echo "  kernel wrapper: $(wc -c < "$WORK/kernel") bytes, sha256=$(sha256sum "$WORK/kernel" | awk '{print $1}')"
)

echo "=== [2/5] Compiling KeenPlus C4 Device Tree (DTB + DTBO header) ==="
python3 - "$REPO_ROOT/dts/keenplus-c4.dts" "$WORK/dtb" <<'PY'
import pathlib, struct, subprocess, sys
dts = pathlib.Path(sys.argv[1]).read_bytes()
raw_dtb = subprocess.check_output(['dtc', '-q', '-I', 'dts', '-O', 'dtb'], input=dts)
total_size = 64 + len(raw_dtb)
hdr = struct.pack('>8I', 0xd7b7ab1e, total_size, 32, 32, 1, 32, 2048, 0)
entry = struct.pack('>8I', len(raw_dtb), 64, 0, 0, 0, 0, 0, 0)
pathlib.Path(sys.argv[2]).write_bytes(hdr + entry + raw_dtb)
print(f'  dtb: {total_size} bytes (fdt={len(raw_dtb)} bytes)')
PY

echo "=== [3/5] Building all 69 out-of-tree modules against strict GKI KMI ABI ==="
ALL_SYMVERS="$WORK/all.symvers"
cp "$DIST/vmlinux.symvers" "$ALL_SYMVERS"

strip_and_collect() {
    local ko="$1"
    local name
    name="$(basename "$ko")"
    llvm-strip --strip-debug "$ko" -o "$WORK/tmp.ko"
    llvm-objcopy --remove-section=.BTF --remove-section=.BTF.base "$WORK/tmp.ko" "$MOD_OUT/$name"
}

build_group() {
    local tag="$1" src_dir="$2" extra_syms="${3:-}" extra_make="${4:-}"
    local bdir="$WORK/build/$tag"
    mkdir -p "$(dirname "$bdir")"
    cp -a "$src_dir" "$bdir"
    local log="$WORK/build/${tag//\//_}.log"
    echo "  -> building $tag ..."
    # shellcheck disable=SC2086
    make -s -C "$KDIR" M="$bdir" \
        KCFLAGS="-fdebug-prefix-map=$bdir=/usr/src/c4-${tag//\//-}" \
        ${extra_syms:+KBUILD_EXTRA_SYMBOLS="$extra_syms"} \
        $extra_make \
        -j"$JOBS" modules > "$log" 2>&1 || {
            echo "ERROR: build failed in $tag" >&2
            tail -n 40 "$log" >&2
            exit 1
        }
    if [[ -s "$bdir/Module.symvers" ]]; then
        cat "$bdir/Module.symvers" >> "$ALL_SYMVERS"
    fi
    while IFS= read -r -d '' ko; do
        strip_and_collect "$ko"
    done < <(find "$bdir" -name '*.ko' -print0)
}

# 3.0 ZSMALLOC + ZRAM (2 modules, built cleanly out-of-tree from unmodified ACK sources
# so zsmalloc exports carry zero KSYM_FLAG_PROTECTED bits and zram loads on ANY prebuilt
# android17-6 GKI kernel regardless of its ephemeral signing key)
ZSM_STAGE="$WORK/stage/zsmalloc"
mkdir -p "$ZSM_STAGE"
cp "$ACK/mm/zsmalloc.c" "$ZSM_STAGE/"
cat > "$ZSM_STAGE/Kbuild" <<'EOF'
obj-m += zsmalloc.o
ccflags-y += -I$(srctree)/mm
EOF
build_group zsmalloc "$ZSM_STAGE"
ZSM_SYMS="$WORK/build/zsmalloc/Module.symvers"

ZRAM_STAGE="$WORK/stage/zram"
mkdir -p "$ZRAM_STAGE"
cp "$ACK/drivers/block/zram/"*.c "$ACK/drivers/block/zram/"*.h "$ZRAM_STAGE/"
cat > "$ZRAM_STAGE/Kbuild" <<'EOF'
zram-y := zcomp.o zram_drv.o
zram-$(CONFIG_ZRAM_BACKEND_LZO) += backend_lzorle.o backend_lzo.o
zram-$(CONFIG_ZRAM_BACKEND_LZ4) += backend_lz4.o
zram-$(CONFIG_ZRAM_BACKEND_LZ4HC) += backend_lz4hc.o
zram-$(CONFIG_ZRAM_BACKEND_ZSTD) += backend_zstd.o
zram-$(CONFIG_ZRAM_BACKEND_DEFLATE) += backend_deflate.o
zram-$(CONFIG_ZRAM_BACKEND_842) += backend_842.o
zram-$(CONFIG_ZRAM_ANDROID_IOCTL) += zram_ioctl.o
obj-m += zram.o
EOF
build_group zram "$ZRAM_STAGE" "$ZSM_SYMS"

# 3.1 Stage 1 (10 modules)
build_group stage1 "$REPO_ROOT/drivers/stage1"

# 3.2 Stage 2 (2 modules)
build_group stage2 "$REPO_ROOT/drivers/stage2"
STAGE2_SYMS="$WORK/build/stage2/Module.symvers"

# 3.3 Storage SD card (1 module)
build_group storage "$REPO_ROOT/drivers/storage"

# 3.4 USB OTG + MT6370 + I2C5 (9 modules, injects unmodified mt6370-adc.c from ACK)
OTG_STAGE="$WORK/stage/usb_otg"
mkdir -p "$WORK/stage"
cp -a "$REPO_ROOT/drivers/usb/otg" "$OTG_STAGE"
cp "$ACK/drivers/iio/adc/mt6370-adc.c" "$OTG_STAGE/mt6370/mt6370-adc.c"
build_group usb_otg "$OTG_STAGE" "$STAGE2_SYMS"
OTG_SYMS="$WORK/build/usb_otg/Module.symvers"

# 3.5 USB Functions (2 modules)
build_group usb_rndis "$REPO_ROOT/drivers/usb/rndis"
build_group usb_audio_source "$REPO_ROOT/drivers/usb/audio-source"

# 3.6 Audio (6 modules, injects unmodified upstream codec/common files from ACK)
AUD_STAGE="$WORK/stage/audio"
cp -a "$REPO_ROOT/drivers/audio" "$AUD_STAGE"
mkdir -p "$AUD_STAGE/common"
for n in mtk-base-afe.h mtk-afe-fe-dai.h mtk-afe-fe-dai.c mtk-afe-platform-driver.h mtk-afe-platform-driver.c; do
    cp "$ACK/sound/soc/mediatek/common/$n" "$AUD_STAGE/common/$n"
done
cp "$ACK/sound/soc/mediatek/common/mtk-btcvsd.c" "$AUD_STAGE/mtk-btcvsd.c"
cp "$ACK/sound/soc/codecs/mt6357.c" "$ACK/sound/soc/codecs/mt6357.h" "$AUD_STAGE/"
cp "$ACK/drivers/iio/adc/mt6359-auxadc.c" "$AUD_STAGE/mt6359-auxadc.c"
build_group audio "$AUD_STAGE"

# 3.7 Display + GPU + Video (8 modules)
build_group display "$REPO_ROOT/drivers/display"
build_group pvrsrvkm "$REPO_ROOT/drivers/gpu/pvrsrvkm"
PVR_SYMS="$WORK/build/pvrsrvkm/Module.symvers"
build_group gpu_ged "$REPO_ROOT/drivers/gpu/ged"
build_group gpu_diag "$REPO_ROOT/drivers/gpu/diag"
build_group video "$REPO_ROOT/drivers/video"

# 3.8 Connectivity (13 modules in strict symbol dependency chain)
# 3.8a cfg80211 (rfkill-free for CONFIG_MODULE_SIG_PROTECT GKI compatibility + embedded signed wireless-regdb)
REG_STAGE="$WORK/stage/regdb"
mkdir -p "$REG_STAGE"
cp -r "$ACK/net/wireless" "$REG_STAGE/"
cp "$REPO_ROOT/drivers/connectivity/regdb/Kbuild.fragment" "$REG_STAGE/Kbuild"
cp "$REPO_ROOT/drivers/connectivity/regdb/no_rfkill.h" "$REG_STAGE/no_rfkill.h"
python3 -B "$REPO_ROOT/drivers/connectivity/regdb/embed.py" "$REG_STAGE/wireless"
build_group conn_regdb "$REG_STAGE" "" "CONFIG_CFG80211=m CONFIG_CFG80211_USE_KERNEL_REGDB_KEYS=y CONFIG_RFKILL=n"
REG_SYMS="$WORK/build/conn_regdb/Module.symvers"

# 3.8b c4-emi-check
build_group conn_emi "$REPO_ROOT/drivers/connectivity/emi"
EMI_SYMS="$WORK/build/conn_emi/Module.symvers"

# 3.8c Connectivity bundle sharing vendor_headers + conn/common
CONN_WS="$WORK/build/connectivity"
mkdir -p "$CONN_WS"
cp -a "$REPO_ROOT/drivers/connectivity"/{pinctrl,xo,domain,vendor_headers,conn,fm-gps} "$CONN_WS/"

CONN_EXTRA="$EMI_SYMS $REG_SYMS"
for sub in pinctrl xo conn domain fm-gps; do
    echo "  -> building connectivity/$sub ..."
    log="$WORK/build/conn_${sub}.log"
    make -s -C "$KDIR" M="$CONN_WS/$sub" \
        TARGET_BUILD_VARIANT=user \
        KBUILD_EXTRA_SYMBOLS="$CONN_EXTRA" \
        KCFLAGS="-fdebug-prefix-map=$CONN_WS=/usr/src/c4-connectivity" \
        -j"$JOBS" modules > "$log" 2>&1 || {
            echo "ERROR: build failed in connectivity/$sub" >&2
            tail -n 40 "$log" >&2
            exit 1
        }
    if [[ -s "$CONN_WS/$sub/Module.symvers" ]]; then
        cat "$CONN_WS/$sub/Module.symvers" >> "$ALL_SYMVERS"
        CONN_EXTRA="$CONN_EXTRA $CONN_WS/$sub/Module.symvers"
    fi
    while IFS= read -r -d '' ko; do
        strip_and_collect "$ko"
    done < <(find "$CONN_WS/$sub" -name '*.ko' -print0)
done
CONN_SYMS="$CONN_WS/conn/Module.symvers"

# 3.9 Power / DVFS / Thermal / Battery (7 modules)
build_group power_cpufreq "$REPO_ROOT/drivers/power/cpufreq"
build_group power_gpufreq "$REPO_ROOT/drivers/power/gpufreq" "$PVR_SYMS"
GPUFREQ_SYMS="$WORK/build/power_gpufreq/Module.symvers"
build_group power_perfmgr "$REPO_ROOT/drivers/power/perfmgr" "$GPUFREQ_SYMS"
build_group power_spm "$REPO_ROOT/drivers/power/spm"
build_group power_thermal "$REPO_ROOT/drivers/power/thermal" "$CONN_SYMS"
build_group power_board_ntc "$REPO_ROOT/drivers/power/board-ntc"
build_group power_battery "$REPO_ROOT/drivers/power/battery" "$OTG_SYMS"

# 3.10 Input + Sensors + SoC (10 modules; injects unmodified spi-mt65xx.c & pwm-mediatek.c from ACK)
build_group input_touch "$REPO_ROOT/drivers/input/touch"
build_group input_keypad "$REPO_ROOT/drivers/input/keypad"
build_group input_vibrator "$REPO_ROOT/drivers/input/vibrator"
build_group sensor_iio "$REPO_ROOT/drivers/sensors/msa311-iio"
build_group sensor_mtk "$REPO_ROOT/drivers/sensors/msa311-mtk"
SOC_STAGE="$WORK/stage/soc"
cp -a "$REPO_ROOT/drivers/soc" "$SOC_STAGE"
cp "$ACK/drivers/spi/spi-mt65xx.c" "$SOC_STAGE/spi-mt65xx.c"
cp "$ACK/drivers/pwm/pwm-mediatek.c" "$SOC_STAGE/pwm-mediatek.c"
build_group soc "$SOC_STAGE"

echo "=== [4/5] Verifying STRICT 5-pillar GKI KMI + ABI + SIG_PROTECT compliance across all 69 modules ==="
python3 - "$MOD_OUT" "$ALL_SYMVERS" "$DIST/kernel.release" "$DIST/abi_symbollist.raw" "$KDIR/protected_module_names_list" "$REPO_ROOT/tools/check-kmi.mjs" <<'PY'
import json, pathlib, subprocess, sys

mod_dir = pathlib.Path(sys.argv[1])
symvers = pathlib.Path(sys.argv[2])
release_p = pathlib.Path(sys.argv[3])
abi_p = pathlib.Path(sys.argv[4])
prot_p = pathlib.Path(sys.argv[5])
checker = pathlib.Path(sys.argv[6])

kos = sorted(mod_dir.glob('*.ko'))
assert len(kos) == 69, f'Expected 69 modules, got {len(kos)}: {[p.name for p in kos]}'

# Collect exported symbols from ALL 69 OOT modules
mod_exports = set()
for ko in kos:
    nm = subprocess.check_output(['llvm-nm', '--defined-only', str(ko)], text=True)
    for line in nm.splitlines():
        parts = line.split()
        if len(parts) >= 3 and parts[2].startswith('__crc_'):
            mod_exports.add(parts[2][6:])

abi = set(abi_p.read_text().split()) | mod_exports | {'module_layout'}
prot_basenames = {pathlib.Path(l.strip()).name for l in prot_p.read_text().splitlines() if l.strip()}
rel = release_p.read_text().strip()

abi_violations = {}
prot_violations = []
kflag_violations = {}
modver_missing = []

for ko in kos:
    # Pillar 3: No CONFIG_MODULE_SIG_PROTECT module name collision
    mname = subprocess.check_output(['modinfo', '-F', 'name', str(ko)], text=True).strip()
    if mname in prot_basenames or ko.stem in prot_basenames:
        prot_violations.append((ko.name, mname))

    secs = subprocess.check_output(['llvm-readelf', '-S', str(ko)], text=True)

    # Pillar 4: Zero KSYM_FLAG_PROTECTED (0x02) exports in __kflagstab
    if '__kflagstab' in secs:
        kf = mod_dir / '.tmp.kflagstab'
        subprocess.check_call(['llvm-objcopy', f'--dump-section=__kflagstab={kf}', str(ko)])
        bad_flags = [i for i, b in enumerate(kf.read_bytes()) if b & 0x02]
        kf.unlink(missing_ok=True)
        if bad_flags:
            kflag_violations[ko.name] = bad_flags

    # Pillar 5: MODVERSIONS present (required for cross-sublevel same_magic())
    if not (('__version_ext_names' in secs and '__version_ext_crcs' in secs) or '__versions' in secs):
        modver_missing.append(ko.name)

    # Pillar 2: Strict abi_symbollist.raw allowlist (zero non-ABI vmlinux imports)
    imps = {l.split()[-1] for l in subprocess.check_output(['llvm-nm', '-u', str(ko)], text=True).splitlines() if l.split()}
    bad = sorted(imps - abi)
    if bad:
        abi_violations[ko.name] = bad

    # Pillar 1: Exact KMI symbol CRC verification
    out = subprocess.check_output(['node', str(checker), str(ko), str(symvers), str(release_p)], text=True)
    res = json.loads(out)
    assert res['staticMatch'] and not res['errors'] and not res['warnings'], (ko.name, res)

assert not prot_violations, f'CONFIG_MODULE_SIG_PROTECT name collisions: {prot_violations}'
assert not kflag_violations, f'KSYM_FLAG_PROTECTED exports found: {kflag_violations}'
assert not modver_missing, f'Modules missing MODVERSIONS (sublevel-unsafe): {modver_missing}'
assert not abi_violations, f'NON-GKI-ABI symbol imports found: {abi_violations}'
print(f'PASS STRICT 5-PILLAR GKI KMI+ABI+SIG_PROTECT verified for all {len(kos)}/69 modules against {rel}')
PY

echo "=== [5/5] Packing & AVB-signing boot_a.img, vendor_boot_a.img, and vbmeta_a.img ==="
PACK_EXTRA=()
if [[ -n "${TWRP_CPIO:-}" ]]; then
    echo "  -> integrating freshly built TWRP ramdisk ($TWRP_CPIO) ..."
    python3 -B "$REPO_ROOT/tools/integrate_twrp.py" \
        --twrp-cpio "$TWRP_CPIO" \
        --base-skeleton "$REPO_ROOT/prebuilt/vendor_ramdisk_skeleton.cpio.zst" \
        --out "$WORK/vendor_ramdisk_skeleton_twrp.cpio.zst"
    PACK_EXTRA+=(--twrp-skeleton "$WORK/vendor_ramdisk_skeleton_twrp.cpio.zst")
fi
python3 -B "$REPO_ROOT/tools/pack_images.py" \
    --repo "$REPO_ROOT" \
    --kernel "$WORK/kernel" \
    --dtb "$WORK/dtb" \
    --modules-dir "$MOD_OUT" \
    --work-dir "$WORK/pack" \
    --out-dir "$OUT_DIR" \
    "${PACK_EXTRA[@]}"
