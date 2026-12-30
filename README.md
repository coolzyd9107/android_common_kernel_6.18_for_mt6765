# KeenPlus C4 — Android 17 GKI 6.18 (`android17-6`) Kernel & Vendor Module Source

**English** | [简体中文](README_zh.md)

Complete, self-contained kernel/module source tree and image packaging system for **KeenPlus C4 (MT6762 / MT6765)** running official **Android 17 GKI `6.18.39-android17-6` (KMI Generation 6 / `kg6`)** on AOSP / PixelOS GSI.

> **Branch Structure**: The `main` branch contains **only** the GitHub Actions cloud-build workflow (`.github/workflows/build-kernel.yml`), repository documentation, and open-source license files — zero kernel source code. Each MT6765/MT6762 device keeps its complete source tree in its own branch (`C4`, etc.).

## Full GKI ABI Alignment & Prebuilt GKI Swappability (`android17-6`, `sublevel >= 39`)

Every single one of the **69 modules** in `vendor_boot_a.img` is compiled out-of-tree from source and enforced by a **5-pillar GKI compliance gate** in `build.sh`:

1. **Exact KMI CRC Match**: All 69 modules pass `tools/check-kmi.mjs` against `vmlinux.symvers` with zero CRC warnings or errors.
2. **Strict GKI ABI Allowlist**: Zero non-`abi_symbollist.raw` `vmlinux` symbol imports across all 69 modules.
3. **Zero `CONFIG_MODULE_SIG_PROTECT` Collisions**: `cfg80211.ko` is compiled `rfkill`-free (`no_rfkill.h`), eliminating the GKI-protected `rfkill.ko` collision.
4. **Zero `KSYM_FLAG_PROTECTED` Exports**: `zsmalloc.ko` and `zram.ko` are compiled cleanly out-of-tree from unmodified ACK sources so `zsmalloc` never stamps `KSYM_FLAG_PROTECTED` onto `zs_obj_read_sg_begin`/`zs_obj_read_sg_end`, enabling `zram.ko` to load under any prebuilt `android17-6` kernel regardless of its ephemeral signing key.
5. **Cross-Sublevel `MODVERSIONS`**: Every module carries full `MODVERSIONS` (`__version_ext_names`/`__version_ext_crcs`) so Linux's `same_magic()` accepts any prebuilt **`6.18.x-android17-6`** GKI kernel with **`x >= 39`** (including newer monthly security updates and `android17-6.18-lts` KMI 6 builds) without rebuilding `vendor_boot_a.img`.

### Swapping in Any Prebuilt `6.18.x-android17-6` GKI Kernel (Zero Compiler Required)

KeenPlus C4's MediaTek LK bootloader loads kernels at `0x40080000` (512 KiB aligned), while standard ARM64 4K GKI `Image` requires 2 MiB alignment (`0x40200000`). Use `tools/wrap_prebuilt_gki.py` to wrap **any** official or third-party prebuilt `6.18.x-android17-6` (`x >= 39`) `Image`, `Image.gz`, `Image.lz4`, or `boot.img` into an AVB-signed C4 `boot_a.img` — no C compiler, no `vendor_boot_a.img` rebuild, and no `vbmeta_a.img` reflash needed (`vbmeta_a.img` chains `boot` to `prebuilt/testkey_rsa2048.pem`):

```bash
python3 tools/wrap_prebuilt_gki.py \
    --input /path/to/prebuilt/Image_or_Image.gz_or_boot.img \
    --base-boot out/boot_a.img \
    --out boot_a_custom.img

fastboot flash boot_a boot_a_custom.img
fastboot reboot
```

## Hardware Support Status (`c4-r1` / `kg6`)

| Subsystem | Modules / Components | Status |
| --- | --- | --- |
| Core SoC & PMIC | `clk-mtk-c4`, `pinctrl-mt6765-c4`, `irq-mtk-sysirq`, `mtk-pmic-wrap`, `mt6397-core`, `mt6357-regulator` (VSRAM fix), `mtk_wdt`, `8250_mtk`, `mtk-efuse`, `c4-hwrng`, `spi-mt65xx`, `pwm-mediatek`, `c4-reboot-mode` | Working |
| Storage (eMMC & microSD) | `mtk-sd` (R1B/CMD38 30s erase fix), `c4-msdc1` (`externdevice` UHS-I TF card) | Working |
| Display & GPU | `c4-lk-drm` (zero-vblank-stall ARM64 non-temporal `ldnp`/`stnp` NEON scanout, 4-slot vmap cache, 56 Hz vblank, PWM backlight), `pvrsrvkm` (PowerVR GE8320 + EFUSE-aware MFGPLL DVFS), `c4_ged`, `c4_gpu_status`, HWC vendor overlay | Working |
| Multimedia / Video | `c4-m4u`, `c4_ion`, `c4-vcodec`, `c4-cmdq` (GCE) | Working |
| Audio (Speaker, Mic, 3.5mm Jack, BT) | `snd-soc-c4-afe`, `snd-soc-c4-card`, `snd-soc-c4-accdet`, `snd-soc-mt6357`, `mt6359-auxadc`, `mtk-btcvsd`, `c4-audio-source`, GSI volume tables + BesLoudness HAL DRC overlay | Working |
| Connectivity | `cfg80211` (`rfkill`-free, embedded signed wireless-regdb), `c4-emi-check`, `c4-xo-r63`, `c4-conn-pd`, `connadp`, `wmt_drv`, `wmt_chrdev_wifi`, `bt_drv_connac1x`, `wlan_drv_gen4m`, `fmradio_drv_mt6631`, `gps_drv` | Working |
| USB & Charging | `i2c-mt65xx`, `mt6370`, `mt6370-adc`, `mt6370-charger`, `c4-tcpc-mt6370`, `c4-i2c5-status`, `phy-mtk-tphy`, `phy-generic`, `musb_hdrc`, `mediatek_musb` (dual-role OTG/ADB/MTP), `usb_f_rndis`, `c4_battery` | Working |
| Performance, OC, Thermal & Memory | `c4-cpufreq` (Big 2201 MHz / Little 1700 MHz / CCI 1051 MHz, 4 ms `schedutil` rate limit), `c4-gpufreq` (680 MHz on `seg_code=0x09` Helio P22 / up to 750 MHz on MT6765, 16 ms blur-ready DVFS), `c4-perfmgr` (passive input CPU+CCI+GPU boost), `c4-spm`, `c4-thermal`, `c4-board-ntc`, OOT `zsmalloc` + `zram` (75% / ~2.0 GiB LZ4), `transparent_hugepage=never`, 11-entry verified read-only `/vendor/` overlay (56 Hz SF phase offsets, BIG-core isolation + `uclamp`, LMKD PSI, dead modem daemon disable) | Working |
| Input, Sensors & RTC | `c4_touch`, `c4_kpd`, `mtk-pmic-keys`, `c4-vibrator`, `c4-msa311-iio`, `c4-msa311-mtk`, `rtc-mt6397` | Working |

*(Note: KeenPlus C4 is an MP4 device without physical camera, flash LED, cellular modem/SIM, or ALS/PS sensors.)*

## Recommended PHH GSI Smoothness Settings (Android 17)

On PHH-based Android 17 GSIs (such as PixelOS), `Settings -> Phh Treble Settings -> Misc features` overrides blur and SurfaceFlinger backpressure properties at boot. For optimal smoothness on PowerVR GE8320 + 2.6 GiB RAM, configure:

1. **Background blur** -> `Disabled` (or disable *Allow window-level blurs* in Developer Options)
2. **Enable SurfaceFlinger GL backpressure** -> `OFF`
3. **Scroll boost** -> `ON`
4. **RenderEngine backend** -> `skiaglthreaded`

## Cloud Build (GitHub Actions) & Optional TWRP Integration

- **Default Build (`build_twrp: false`)**: Produces clean, TWRP-free images (`boot_a.img`, `vendor_boot_a.img` with stock recovery, and `vbmeta_a.img`). No prebuilt TWRP binaries are stored in this repository.
- **TWRP Build (`build_twrp: true`)**:
  1. Open the **Actions** tab and select **Build KeenPlus C4 (GKI 6.18)** -> **Run workflow** (Branch `C4`).
  2. Enable `build_twrp: true`.
  3. Keep the default `twrp_device_tree_url` (`https://github.com/coolzyd9107/twrp_device_tree_keenplus_c4.git`) or specify any custom `.git` TWRP device tree repository.
  4. Optionally set `release_tag` (e.g., `c4-r1`) to publish a GitHub Release automatically.
  5. Outputs include both clean stock-recovery images (`vendor_boot_a.img` + `vbmeta_a.img`) and freshly compiled TWRP images (`vendor_boot_a_twrp.img` + `vbmeta_a_twrp.img`), sharing the same pure GKI `boot_a.img`.

## Local Build (Linux / WSL2)

```bash
export GKI_ROOT="$HOME/gki-6.18-c4-root"
mkdir -p "$GKI_ROOT/dist"

# 1. Fetch official GKI 6.18.39-android17-6 (ab17322093) artifacts & pinned AOSP toolchains
python3 tools/get_gki.py --build-id 17322093 --out "$GKI_ROOT/dist" \
    Image vmlinux.symvers abi_symbollist.raw gki-info.txt \
    kernel-headers.tar.gz system_dlkm_staging_archive.tar.gz
bash tools/fetch_aosp.sh "$GKI_ROOT" device.env

# 2. Prepare KMI-aligned kernel output directory
bash tools/prep_kdir.sh "$GKI_ROOT" device.env

# 3. Build clean TWRP-free images (optionally pass TWRP_CPIO=/path/to/ramdisk-recovery.cpio to also emit *_twrp.img)
bash ./build.sh
```

Outputs are written to `out/`:
- `out/boot_a.img` (32 MiB, AVB signed, pure official GKI 6.18)
- `out/vendor_boot_a.img` (64 MiB, AVB signed, stock recovery + 69 modules + DTB)
- `out/vbmeta_a.img` (8 MiB, AVB signed)
- `out/vendor_boot_a_twrp.img` & `out/vbmeta_a_twrp.img` (when `TWRP_CPIO` / `build_twrp` is enabled)

## Flashing (Fastboot, Slot A)

Standard edition (clean stock recovery, no TWRP):

```bash
fastboot flash boot_a out/boot_a.img
fastboot flash vendor_boot_a out/vendor_boot_a.img
fastboot flash vbmeta_a out/vbmeta_a.img
fastboot reboot
```

TWRP edition (GKI 6.18 + TWRP in `vendor_boot_a`, preserving pure swappable GKI `boot_a.img`):

```bash
fastboot flash boot_a out/boot_a.img
fastboot flash vendor_boot_a out/vendor_boot_a_twrp.img
fastboot flash vbmeta_a out/vbmeta_a_twrp.img
fastboot reboot
```

## Root / KernelSU

`boot_a.img` is built completely clean (vanilla `init -> /system/bin/init` ramdisk, zero prebuilt root/KSU binaries in this repository). Users who want KernelSU LKM can patch `boot_a.img` themselves using KernelSU Manager or `ksud` (ensure your KernelSU build supports `android17-6` / KMI 6).

## License

This kernel and out-of-tree driver repository is primarily licensed under the **GNU General Public License v2.0 (`GPL-2.0-only`)** with the Linux syscall exception, matching the Linux kernel and AOSP Android Common Kernel. Build tooling, CI workflows, AOSP packaging utilities, and dual-licensed drivers carry their respective SPDX license headers (`Apache-2.0`, `MIT`, `BSD-3-Clause`, `BSD-2-Clause`, `0BSD`).

- [`LICENSE`](LICENSE) — GNU General Public License v2.0
- [`COPYING`](COPYING) — Linux kernel licensing notice
- [`LICENSES/`](LICENSES) — Full texts of all SPDX licenses and exceptions used in this tree
- [`NOTICE`](NOTICE) — Third-party attributions and per-component license breakdown
