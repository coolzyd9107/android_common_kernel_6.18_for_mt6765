// SPDX-License-Identifier: GPL-2.0-only
/*
 * KeenPlus C4 (MT6762/MT6765) Hardware TRNG via MediaTek ATF BL31 SiP SMC.
 *
 * Binds /hwrng ("mediatek,mt67xx-rng") and queries BL31's TRNG service
 * (MTK_SIP_KERNEL_GET_RND = 0xC200026A) with magic 0x74726e67 ("trng"),
 * returning 4x 32-bit hardware random words per SMC call without touching
 * TrustZone-protected TRNG MMIO registers from EL1.
 */
#include <linux/arm-smccc.h>
#include <linux/hw_random.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/platform_device.h>
#include <linux/string.h>

#define MTK_SIP_KERNEL_GET_RND_AARCH64	0xC200026AUL
#define MTK_SIP_KERNEL_GET_RND_AARCH32	0x8200026AUL
#define MTK_TRNG_MAGIC			0x74726e67UL

struct c4_hwrng_ctx {
	struct hwrng rng;
	unsigned long smc_id;
};

static int c4_hwrng_read(struct hwrng *rng, void *buf, size_t max, bool wait)
{
	struct c4_hwrng_ctx *ctx = container_of(rng, struct c4_hwrng_ctx, rng);
	struct arm_smccc_res res;
	u32 words[4];
	size_t copied = 0;

	(void)wait;

	while (copied < max) {
		size_t chunk;

		arm_smccc_smc(ctx->smc_id, MTK_TRNG_MAGIC, 0, 0, 0, 0, 0, 0, &res);
		if (!res.a0 && !res.a1 && !res.a2 && !res.a3)
			break;
		if ((long)res.a0 == SMCCC_RET_NOT_SUPPORTED)
			break;

		words[0] = (u32)res.a0;
		words[1] = (u32)res.a1;
		words[2] = (u32)res.a2;
		words[3] = (u32)res.a3;

		chunk = min(max - copied, sizeof(words));
		memcpy((u8 *)buf + copied, words, chunk);
		copied += chunk;
	}

	return (int)copied;
}

static bool c4_hwrng_try_smc(unsigned long smc_id, u32 *sample)
{
	struct arm_smccc_res res;

	arm_smccc_smc(smc_id, MTK_TRNG_MAGIC, 0, 0, 0, 0, 0, 0, &res);
	if ((long)res.a0 == SMCCC_RET_NOT_SUPPORTED)
		return false;
	if (!res.a0 && !res.a1 && !res.a2 && !res.a3)
		return false;
	*sample = (u32)res.a0;
	return true;
}

static int c4_hwrng_probe(struct platform_device *pdev)
{
	struct c4_hwrng_ctx *ctx;
	u32 sample = 0;
	int ret;

	if (!of_machine_is_compatible("keenplus,c4"))
		return -ENODEV;

	ctx = devm_kzalloc(&pdev->dev, sizeof(*ctx), GFP_KERNEL);
	if (!ctx)
		return -ENOMEM;

	if (c4_hwrng_try_smc(MTK_SIP_KERNEL_GET_RND_AARCH64, &sample)) {
		ctx->smc_id = MTK_SIP_KERNEL_GET_RND_AARCH64;
	} else if (c4_hwrng_try_smc(MTK_SIP_KERNEL_GET_RND_AARCH32, &sample)) {
		ctx->smc_id = MTK_SIP_KERNEL_GET_RND_AARCH32;
	} else {
		dev_warn(&pdev->dev, "C4 BL31 TRNG SMC unavailable\n");
		return -ENODEV;
	}

	ctx->rng.name = "mt67xx-rng";
	ctx->rng.read = c4_hwrng_read;
	ctx->rng.quality = 900;

	ret = devm_hwrng_register(&pdev->dev, &ctx->rng);
	if (ret)
		return dev_err_probe(&pdev->dev, ret, "register hwrng\n");

	dev_info(&pdev->dev, "C4 BL31 TRNG registered (smc=0x%lx)\n", ctx->smc_id);
	return 0;
}

static const struct of_device_id c4_hwrng_of_match[] = {
	{ .compatible = "mediatek,mt67xx-rng" },
	{}
};
MODULE_DEVICE_TABLE(of, c4_hwrng_of_match);

static struct platform_driver c4_hwrng_driver = {
	.probe = c4_hwrng_probe,
	.driver = {
		.name = "c4-hwrng",
		.of_match_table = c4_hwrng_of_match,
	},
};
module_platform_driver(c4_hwrng_driver);

MODULE_LICENSE("GPL");
MODULE_DESCRIPTION("KeenPlus C4 MT6765 BL31 Hardware TRNG Driver");
