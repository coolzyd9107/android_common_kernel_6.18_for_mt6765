# KeenPlus C4 — Android 17 GKI 6.18 (`android17-6`) 内核与外围驱动源码

[English](README.md) | **简体中文**

适用于 **KeenPlus C4（MT6762 / MT6765）** 运行 AOSP / PixelOS Android 17 GSI 的完整、自包含内核外围模块源码树与镜像打包体系，基于 Google 官方 **Android 17 GKI `6.18.39-android17-6`（KMI 6 / `kg6`）**。

> **分支说明**：`main` 分支仅保留 GitHub Actions 云编译工作流（`.github/workflows/build-kernel.yml`）、仓库文档与开源许可文件，不包含内核源码；每台设备在各自独立分支中维护完整源码（本分支为 `C4`）。

## 完整 GKI ABI 对齐与预构建内核自由替换（`android17-6`，子版本 `>= 39`）

`vendor_boot_a.img` 内的全部 **69 个驱动模块** 均由源码外围编译，并在 `build.sh` 中通过 **5 重严格 GKI 合规门禁**：

1. **精确 KMI 符号 CRC 校验**：69/69 模块全部通过 `tools/check-kmi.mjs` 对 `vmlinux.symvers` 的零告警校验。
2. **严格官方 ABI 白名单**：全部模块零引用 `abi_symbollist.raw` 之外的非公开内核符号。
3. **零 `CONFIG_MODULE_SIG_PROTECT` 冲突**：`cfg80211.ko` 采用无 `rfkill` 编译方案（`no_rfkill.h`），彻底避开受 GKI 保护的 `rfkill.ko` 冲突。
4. **零 `KSYM_FLAG_PROTECTED` 导出**：`zsmalloc.ko` 与 `zram.ko` 基于未修改的 ACK 源码纯外围编译，彻底摆脱对 `system_dlkm` 临时签名密钥的绑定。
5. **跨子版本 `MODVERSIONS` 支持**：所有模块均携带完整 `MODVERSIONS`（`__version_ext_names`/`__version_ext_crcs`），可直接兼容任意同 KMI 且子版本 **`>= 6.18.39`** 的 **`6.18.x-android17-6`** 预构建 GKI 内核（含后续月度安全更新与 `android17-6.18-lts` 构建），无需重新编译 `vendor_boot_a.img`。

### 免编译器替换任意 `6.18.x-android17-6` 预构建 GKI 内核

由于 MT6765 原厂 LK 引导器将内核加载在 `0x40080000`（512 KiB 对齐），而标准 ARM64 4K GKI `Image` 要求 2 MiB 对齐（`0x40200000`），使用仓库自带的 `tools/wrap_prebuilt_gki.py` 即可将任意官方或第三方 `6.18.x-android17-6`（`x >= 39`）的 `Image`、`Image.gz`、`Image.lz4` 或 `boot.img` 打包为已 AVB 签名的 C4 `boot_a.img`——无需 C 编译器、无需重编 `vendor_boot_a.img`、也无需重刷 `vbmeta_a.img`：

```bash
python3 tools/wrap_prebuilt_gki.py \
    --input /path/to/prebuilt/Image_or_Image.gz_or_boot.img \
    --base-boot out/boot_a.img \
    --out boot_a_custom.img

fastboot flash boot_a boot_a_custom.img
fastboot reboot
```

## 硬件功能支持清单（`c4-r1` / `kg6`）

| 子系统 | 模块与组件 | 状态 |
| --- | --- | --- |
| 核心 SoC 与电源管理 | `clk-mtk-c4`、`pinctrl-mt6765-c4`、`irq-mtk-sysirq`、`mtk-pmic-wrap`、`mt6397-core`、`mt6357-regulator`（VSRAM 修复）、`mtk_wdt`、`8250_mtk`、`mtk-efuse`、`c4-hwrng`、`spi-mt65xx`、`pwm-mediatek`、`c4-reboot-mode` | 正常 |
| 存储（eMMC 与 TF 卡） | `mtk-sd`（R1B/CMD38 30s 擦除超时修复）、`c4-msdc1`（外置 UHS-I microSD 卡） | 正常 |
| 显示与 GPU | `c4-lk-drm`（无 VBlank 阻塞的 ARM64 非缓存流式 `ldnp`/`stnp` NEON 扫描输出、4 槽 vmap 缓存、56 Hz 硬件 VSync、PWM 背光）、`pvrsrvkm`（PowerVR GE8320 + EFUSE 感知 MFGPLL 调频）、`c4_ged`、`c4_gpu_status`、HWC 只读覆盖 | 正常 |
| 多媒体与视频编解码 | `c4-m4u`、`c4_ion`、`c4-vcodec`、`c4-cmdq`（GCE） | 正常 |
| 音频（扬声器、麦克风、3.5mm 耳机、蓝牙） | `snd-soc-c4-afe`、`snd-soc-c4-card`、`snd-soc-c4-accdet`、`snd-soc-mt6357`、`mt6359-auxadc`、`mtk-btcvsd`、`c4-audio-source`、GSI 响度曲线与 BesLoudness HAL DRC 只读覆盖 | 正常 |
| 无线连接 | `cfg80211`（无 `rfkill` 依赖，内嵌签名无线电监管库）、`c4-emi-check`、`c4-xo-r63`、`c4-conn-pd`、`connadp`、`wmt_drv`、`wmt_chrdev_wifi`、`bt_drv_connac1x`、`wlan_drv_gen4m`、`fmradio_drv_mt6631`、`gps_drv` | 正常 |
| USB 与充电 | `i2c-mt65xx`、`mt6370`、`mt6370-adc`、`mt6370-charger`、`c4-tcpc-mt6370`、`c4-i2c5-status`、`phy-mtk-tphy`、`phy-generic`、`musb_hdrc`、`mediatek_musb`（OTG/ADB/MTP 双角色）、`usb_f_rndis`、`c4_battery` | 正常 |
| 性能、超频、温控与内存优化 | `c4-cpufreq`（大核 2201 MHz / 小核 1700 MHz / CCI 1051 MHz，4 ms `schedutil` 调频防抖）、`c4-gpufreq`（Helio P22 `seg_code=0x09` 680 MHz / MT6765 最高 750 MHz，16 ms 模糊友好 DVFS）、`c4-perfmgr`（输入事件自动提频）、`c4-spm`、`c4-thermal`、`c4-board-ntc`、外围 `zsmalloc` + `zram`（75% / 约 2.0 GiB LZ4）、`transparent_hugepage=never`、11 项经 SHA-256 校验的只读 `/vendor/` 覆盖（56 Hz SurfaceFlinger 相位优化、大核隔离与 `uclamp` 调度、LMKD PSI 调优、禁用无基带僵尸守护进程） | 正常 |
| 输入、传感器与 RTC | `c4_touch`、`c4_kpd`、`mtk-pmic-keys`、`c4-vibrator`、`c4-msa311-iio`、`c4-msa311-mtk`、`rtc-mt6397` | 正常 |

> 说明：KeenPlus C4 本身为 MP4 播放器，硬件上无摄像头、闪光灯、蜂窝基带/SIM 卡槽及光距传感器。

## Android 17 PHH GSI 流畅度推荐设置

在基于 PHH 的 Android 17 GSI（如 PixelOS）上，`设置 -> Phh Treble Settings -> Misc features` 中的持久化属性会在开机时覆盖系统模糊与背压配置。为在 PowerVR GE8320 与 2.6 GiB 内存上获得最佳流畅度，建议配置以下四项后重启生效：

1. **Background blur** → **`Disabled`**（或在开发者选项中关闭「允许窗口级模糊」）
2. **Enable SurfaceFlinger GL backpressure** → **关闭**
3. **Scroll boost** → **开启**
4. **RenderEngine backend** → **`skiaglthreaded`**

## GitHub Actions 云编译与可选 TWRP 源码集成

- **默认构建（`build_twrp: false`）**：产出纯净不含 TWRP 的镜像（`boot_a.img`、带原厂 Recovery 的 `vendor_boot_a.img` 与 `vbmeta_a.img`）；本仓库源码树不内置任何预编译 TWRP 文件。
- **带 TWRP 构建（`build_twrp: true`）**：
  1. 进入仓库 **Actions** 页面，选择 **Build KeenPlus C4 (GKI 6.18)** → **Run workflow**（分支选择 `C4`）。
  2. 勾选 `build_twrp: true`。
  3. 保持默认 `twrp_device_tree_url`（`https://github.com/coolzyd9107/twrp_device_tree_keenplus_c4.git`）或自定义填写任意 TWRP 设备树 `.git` 地址。
  4. 可选填写 `release_tag`（如 `c4-r1`）自动发布 GitHub Release。
  5. 构建完成后会同时产出纯净原厂 Recovery 版（`vendor_boot_a.img` + `vbmeta_a.img`）和带 TWRP 版（`vendor_boot_a_twrp.img` + `vbmeta_a_twrp.img`），两者共用同一个纯净 GKI `boot_a.img`。

## 本地编译（Linux / WSL2）

```bash
export GKI_ROOT="$HOME/gki-6.18-c4-root"
mkdir -p "$GKI_ROOT/dist"

# 1. 拉取官方 GKI 6.18.39-android17-6 (ab17322093) 产物与固定版本 AOSP 工具链
python3 tools/get_gki.py --build-id 17322093 --out "$GKI_ROOT/dist" \
    Image vmlinux.symvers abi_symbollist.raw gki-info.txt \
    kernel-headers.tar.gz system_dlkm_staging_archive.tar.gz
bash tools/fetch_aosp.sh "$GKI_ROOT" device.env

# 2. 准备与官方 GKI KMI 完全一致的内核构建目录
bash tools/prep_kdir.sh "$GKI_ROOT" device.env

# 3. 编译纯净无 TWRP 镜像（如需同时生成带 TWRP 镜像，可传入 TWRP_CPIO=/path/to/ramdisk-recovery.cpio）
bash ./build.sh
```

构建产物位于 `out/` 目录：
- `out/boot_a.img`（32 MiB，已 AVB 签名，纯净官方 GKI 6.18）
- `out/vendor_boot_a.img`（64 MiB，已 AVB 签名，原厂 Recovery + 69 模块 + DTB）
- `out/vbmeta_a.img`（8 MiB，已 AVB 签名）
- `out/vendor_boot_a_twrp.img` 与 `out/vbmeta_a_twrp.img`（启用 `TWRP_CPIO` / `build_twrp` 时额外生成）

## Fastboot 刷入（A 槽位）

标准纯净版（原厂 Recovery，不含 TWRP）：

```bash
fastboot flash boot_a out/boot_a.img
fastboot flash vendor_boot_a out/vendor_boot_a.img
fastboot flash vbmeta_a out/vbmeta_a.img
fastboot reboot
```

带 TWRP 版（GKI Header v3 架构将 TWRP 集成于 `vendor_boot_a`，后续随意替换官方或 KernelSU 修补的 GKI `boot_a.img` 不会丢失 TWRP）：

```bash
fastboot flash boot_a out/boot_a.img
fastboot flash vendor_boot_a out/vendor_boot_a_twrp.img
fastboot flash vbmeta_a out/vbmeta_a_twrp.img
fastboot reboot
```

## Root / KernelSU 说明

本仓库构建的 `boot_a.img` 完全纯净（原版 `/init -> /system/bin/init` ramdisk，源码树零 KernelSU/Root 预编译文件）。如需 KernelSU LKM，请自行使用 KernelSU 管理器或 `ksud` 修补 `boot_a.img`（请确认所用 KernelSU 版本支持 `android17-6` / KMI 6）。

## 开源协议

本仓库内核与外围驱动代码主体遵循 **GNU 通用公共许可证第 2 版（`GPL-2.0-only`）** 及 Linux 系统调用例外条款，与上游 Linux 内核及 AOSP Android Common Kernel 保持一致；构建工具、CI 工作流、AOSP 打包脚本及双许可驱动遵循各自文件头部的 SPDX 许可声明（`Apache-2.0`、`MIT`、`BSD-3-Clause`、`BSD-2-Clause`、`0BSD`）。

- [`LICENSE`](LICENSE) — GNU General Public License v2.0 完整文本
- [`COPYING`](COPYING) — Linux 内核标准许可声明
- [`LICENSES/`](LICENSES) — 本源码树涉及的全部 SPDX 协议与例外条款原文
- [`NOTICE`](NOTICE) — 第三方版权归属与逐组件协议清单
