/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef _C4_MT6765_CLK_H
#define _C4_MT6765_CLK_H

/* Include after ACK's dt-bindings/clock/mt6765-clk.h, in both the
 * out-of-tree provider and the C4 device tree. Preserve all 64 ACK IDs. */
#if !defined(CLK_IFR_NR_CLK) || CLK_IFR_NR_CLK != 64 || defined(CLK_IFR_PMIC_AP)
#error "C4 clock extension requires the original 64-entry ACK MT6765 INFRACFG binding"
#endif
#define CLK_IFR_PMIC_AP 64
#undef CLK_IFR_NR_CLK
#define CLK_IFR_NR_CLK 65
#endif
