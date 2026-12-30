/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Compile cfg80211 without depending on GKI-protected net/rfkill/rfkill.ko.
 * Under CONFIG_MODULE_SIG_PROTECT=y, rfkill.ko exports protected symbols and
 * can only be loaded by the exact GKI build whose ephemeral RSA key signed it.
 * Undefining CONFIG_RFKILL* after autoconf.h turns rfkill_* calls in cfg80211
 * into zero-cost inline stubs from <linux/rfkill.h>, enabling 100% portable
 * vendor_boot.img across all prebuilt android17-6 GKI kernels.
 */
#undef CONFIG_RFKILL
#undef CONFIG_RFKILL_MODULE
#undef CONFIG_RFKILL_LEDS
