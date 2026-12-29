# KeenPlus C4 — Android 17 GKI 6.18.32 Kernel & Vendor Module Source (`C4` branch)

Complete, self-contained kernel/module source tree and image packaging system for **KeenPlus C4 (MT6762 / MT6765)** running official **Android 17 GKI `6.18.32-android17-5-ga664698f7c64-ab17313067-4k`** on AOSP / PixelOS GSI.

> **Branch Structure**: The `main` branch intentionally contains **only** the GitHub Actions cloud-build workflow (`.github/workflows/build-kernel.yml`) with zero kernel source code. Each MT6765/MT6762 device keeps its complete source tree in its own branch (`C4`, etc.).

## Hardware Support Status (Beta 1 / R109-GSI)

| Subsystem | Modules / Components | Status |
| --- | --- | --- |
| Core SoC & PMIC | `clk-mtk-c4`, `pinctrl-mt6765-c4`, `irq-mtk-sysirq`, `mtk-pmic-wrap`, `mt6397-core`, `mt6357-regulator` (VSRAM fix), `mtk_wdt`, `8250_mtk`, `mtk-efuse`, `c4-hwrng`, `spi-mt65xx`, `pwm-mediatek`, `c4-reboot-mode` | Working |
| Storage (eMMC & microSD) | `mtk-sd` (R1B/CMD38 30s erase fix), `c4-msdc1` (`externdevice` UHS-I TF card) | Working |
| Display & GPU | `c4-lk-drm` (NEON scanout, 56 Hz vblank, PWM backlight), `pvrsrvkm` (PowerVR GE8320 + DVFS), `c4_ged`, `c4_gpu_status`, HWC vendor overlay | Working |
| Multimedia / Video | `c4-m4u`, `c4_ion`, `c4-vcodec`, `c4-cmdq` (GCE) | Working |
| Audio (Speaker, Mic, 3.5mm Jack, BT) | `snd-soc-c4-afe`, `snd-soc-c4-card`, `snd-soc-c4-accdet`, `snd-soc-mt6357`, `mt6359-auxadc`, `mtk-btcvsd`, `c4-audio-source`, GSI volume tables + BesLoudness HAL DRC overlay | Working |
| Connectivity | `rfkill`, `cfg80211` (embedded signed wireless-regdb), `c4-emi-check`, `c4-xo-r63`, `c4-conn-pd`, `connadp`, `wmt_drv`, `wmt_chrdev_wifi`, `bt_drv_connac1x`, `wlan_drv_gen4m`, `fmradio_drv_mt6631`, `gps_drv` | Working |
| USB & Charging | `i2c-mt65xx`, `mt6370`, `mt6370-adc`, `mt6370-charger`, `c4-tcpc-mt6370`, `c4-i2c5-status`, `phy-mtk-tphy`, `phy-generic`, `musb_hdrc`, `mediatek_musb` (dual-role OTG/ADB/MTP), `usb_f_rndis`, `c4_battery` | Working |
| Performance, Thermal & Power | `c4-cpufreq`, `c4-gpufreq`, `c4-perfmgr`, `c4-spm`, `c4-thermal`, `c4-board-ntc`, `zsmalloc`, `zram` | Working |
| Input, Sensors & RTC | `c4_touch`, `c4_kpd`, `mtk-pmic-keys`, `c4-vibrator`, `c4-msa311-iio`, `c4-msa311-mtk`, `rtc-mt6397` | Working |

*(Note: KeenPlus C4 is an MP4 device without physical camera, flash LED, cellular modem/SIM, or ALS/PS sensors.)*

## Cloud Build (GitHub Actions)

- **Automatic**: Every push to branch `C4` triggers `.github/workflows/build-kernel.yml`, which calls the single shared reusable workflow on `main`.
- **Manual**:
  1. Open the **Actions** tab on the repository.
  2. Select **Build KeenPlus C4 (GKI 6.18)** -> **Run workflow** (with **Use workflow from: Branch `C4`**), or run **Build MT6765 Android 17 GKI 6.18 Images** from `main` with `device_branch: C4`.
  3. Optionally set `release_tag` if you want a GitHub Release published.
  4. Download the artifact containing `boot_a.img`, `vendor_boot_a.img`, `vbmeta_a.img`, `SHA256SUMS.txt`, and `build-report.json`.

## Local Build (Linux / WSL2)

```bash
export GKI_ROOT="$HOME/gki-6.18-c4-root"
mkdir -p "$GKI_ROOT/dist"

# 1. Fetch official GKI 6.18.32 (ab17313067) artifacts & pinned AOSP toolchains
python3 tools/get_gki.py --build-id 17313067 --out "$GKI_ROOT/dist"   Image config vmlinux.symvers abi_symbollist.raw gki-info.txt   kernel-headers.tar.gz system_dlkm_staging_archive.tar.gz
bash tools/fetch_aosp.sh "$GKI_ROOT" device.env

# 2. Prepare KMI-aligned kernel output directory
bash tools/prep_kdir.sh "$GKI_ROOT" device.env

# 3. Build kernel stub, DTB, all 70 modules (KMI-verified), and boot/vendor_boot/vbmeta
bash ./build.sh
```

Outputs are written to `out/`:
- `out/boot_a.img` (32 MiB, AVB signed)
- `out/vendor_boot_a.img` (64 MiB, AVB signed)
- `out/vbmeta_a.img` (8 MiB, AVB signed)

## Flashing (Fastboot, Slot A)

```bash
fastboot flash boot_a out/boot_a.img
fastboot flash vendor_boot_a out/vendor_boot_a.img
fastboot flash vbmeta_a out/vbmeta_a.img
fastboot reboot
```

## Root / KernelSU

`boot_a.img` is built completely clean (vanilla `init -> /system/bin/init` ramdisk, zero prebuilt root/KSU binaries in this repository). Users who want KernelSU LKM can patch `boot_a.img` themselves using KernelSU Manager or `ksud`.
