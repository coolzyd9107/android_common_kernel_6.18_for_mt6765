// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2022 Richtek Technology Corp.
 *
 * Author: ChiYuan Huang <cy_huang@richtek.com>
 */

#include <linux/bitfield.h>
#include <linux/bits.h>
#include <linux/delay.h>
#include <linux/interrupt.h>
#include <linux/kernel.h>
#include <linux/mod_devicetable.h>
#include <linux/module.h>
#include <linux/platform_device.h>
#include <linux/pm_wakeirq.h>
#include <linux/regmap.h>
#include <linux/regulator/consumer.h>
#include <linux/usb/tcpci.h>
#include <linux/usb/tcpm.h>

#define MT6370_REG_BMC_CTRL0		0x87
#define MT6370_REG_BMC_CTRL1		0x88
#define MT6370_REG_BMC_RESET		0x8D
#define MT6370_REG_BMCIO_RXDZSEL	0x93
#define MT6370_REG_MT_INT		0x98
#define MT6370_REG_MT_MASK		0x99
#define MT6370_REG_BMCIO_RXDZEN		0x9A
#define MT6370_REG_SYSCTRL8		0x9B

#define MT6370_AUTOIDLE_MASK		BIT(3)
#define MT6370_SYSCTRL8_IDLE		0x38
#define MT6370_SYSCTRL8_ACTIVE		0x30

#define MT6370_VENDOR_ID		0x29CF
#define MT6370_TCPC_DID_A		0x2170

struct mt6370_priv {
	struct device *dev;
	struct regulator *vbus;
	struct tcpci *tcpci;
	struct tcpci_data tcpci_data;
	bool vconn_en;
	bool pd_rx_en;
};

static const struct reg_sequence mt6370_reg_init[] = {
	REG_SEQ(0xA0, 0x01, 1000),
	REG_SEQ(0x81, 0x38, 0),
	REG_SEQ(0x82, 0x82, 0),
	REG_SEQ(0xBA, 0xFC, 0),
	REG_SEQ(0xBB, 0x50, 0),
	REG_SEQ(0x9E, 0x8F, 0),
	REG_SEQ(0xA1, 0x0A, 0),
	REG_SEQ(0xA2, 0x04, 0),
	REG_SEQ(0xA3, 0x4A, 0),
	REG_SEQ(0xA4, 0x01, 0),
	REG_SEQ(0x95, 0x01, 0),
	REG_SEQ(0x80, 0x71, 0),
	REG_SEQ(0x15, 0x82, 0),
	REG_SEQ(0x1C, 0x00, 0),
	REG_SEQ(0x1F, 0xFF, 0),
	REG_SEQ(0x98, 0xFF, 0),
	REG_SEQ(0x99, 0x00, 0),
	REG_SEQ(0x9A, 0x00, 0),
	REG_SEQ(0x93, 0x80, 0),
	REG_SEQ(0x9B, MT6370_SYSCTRL8_IDLE, 1000),
};

static int mt6370_tcpc_init(struct tcpci *tcpci, struct tcpci_data *data)
{
	u16 did;
	int ret;

	ret = regmap_register_patch(data->regmap, mt6370_reg_init,
				    ARRAY_SIZE(mt6370_reg_init));
	if (ret)
		return ret;

	ret = regmap_raw_read(data->regmap, TCPC_BCD_DEV, &did, sizeof(u16));
	if (ret)
		return ret;

	if (did == MT6370_TCPC_DID_A)
		return regmap_write(data->regmap, TCPC_FAULT_CTRL, 0x80);

	return 0;
}

/*
 * Richtek MT6370/RT1711H requires ROLE_CTRL with DRP=0 + >=500 us settle
 * before tcpci_start_toggling writes DRP=1 + LOOK4CONNECTION, otherwise C-to-C
 * DRP attachment can wedge or raise a spurious CC_STATUS interrupt.
 */
static int mt6370_tcpc_start_drp_toggling(struct tcpci *tcpci,
					  struct tcpci_data *data,
					  enum typec_cc_status cc)
{
	unsigned int reg = 0;
	int ret;

	switch (cc) {
	default:
	case TYPEC_CC_RP_DEF:
		reg |= FIELD_PREP(TCPC_ROLE_CTRL_RP_VAL, TCPC_ROLE_CTRL_RP_VAL_DEF);
		break;
	case TYPEC_CC_RP_1_5:
		reg |= FIELD_PREP(TCPC_ROLE_CTRL_RP_VAL, TCPC_ROLE_CTRL_RP_VAL_1_5);
		break;
	case TYPEC_CC_RP_3_0:
		reg |= FIELD_PREP(TCPC_ROLE_CTRL_RP_VAL, TCPC_ROLE_CTRL_RP_VAL_3_0);
		break;
	}

	if (cc == TYPEC_CC_RD)
		reg |= FIELD_PREP(TCPC_ROLE_CTRL_CC1, TCPC_ROLE_CTRL_CC_RD) |
		       FIELD_PREP(TCPC_ROLE_CTRL_CC2, TCPC_ROLE_CTRL_CC_RD);
	else
		reg |= FIELD_PREP(TCPC_ROLE_CTRL_CC1, TCPC_ROLE_CTRL_CC_RP) |
		       FIELD_PREP(TCPC_ROLE_CTRL_CC2, TCPC_ROLE_CTRL_CC_RP);

	ret = regmap_write(data->regmap, TCPC_ROLE_CTRL, reg);
	if (ret < 0)
		return ret;
	usleep_range(500, 1000);
	return 0;
}

/*
 * Match stock MT6370 mt6370_set_polarity / mt6370_get_cc BMC RX dead-zone
 * selection so PD BMC packets decode reliably on C-to-C 1.5A / 3.0A chargers.
 */
static void mt6370_tcpc_tune_bmc_rx(struct mt6370_priv *priv, u8 cc_stat)
{
	struct regmap *rmap = priv->tcpci_data.regmap;
	unsigned int role = 0;
	bool presenting_rd1, presenting_rd2;
	u8 c1, c2;
	bool rp_def_only = false;

	if (regmap_read(rmap, TCPC_ROLE_CTRL, &role))
		return;

	presenting_rd1 = (cc_stat & TCPC_CC_STATUS_TERM) ||
			 (FIELD_GET(TCPC_ROLE_CTRL_CC1, role) == TCPC_ROLE_CTRL_CC_RD);
	presenting_rd2 = (cc_stat & TCPC_CC_STATUS_TERM) ||
			 (FIELD_GET(TCPC_ROLE_CTRL_CC2, role) == TCPC_ROLE_CTRL_CC_RD);
	c1 = FIELD_GET(TCPC_CC_STATUS_CC1, cc_stat);
	c2 = FIELD_GET(TCPC_CC_STATUS_CC2, cc_stat);

	/* Stock: 0x9A=1, 0x93=0x81 only for SNK_DFT (Rp-Default = 1); else 0x9A=0, 0x93=0x80 */
	if ((presenting_rd1 && c1 == 1 && (!presenting_rd2 || c2 == 0)) ||
	    (presenting_rd2 && c2 == 1 && (!presenting_rd1 || c1 == 0)))
		rp_def_only = true;

	regmap_write(rmap, MT6370_REG_BMCIO_RXDZEN, rp_def_only ? 0x01 : 0x00);
	regmap_write(rmap, MT6370_REG_BMCIO_RXDZSEL, rp_def_only ? 0x81 : 0x80);
}

static int mt6370_tcpc_update_autoidle(struct mt6370_priv *priv)
{
	bool active = priv->vconn_en || priv->pd_rx_en;

	return regmap_write(priv->tcpci_data.regmap, MT6370_REG_SYSCTRL8,
			    active ? MT6370_SYSCTRL8_ACTIVE :
				     MT6370_SYSCTRL8_IDLE);
}

/*
 * Match stock MT6370 mt6370_set_rx_enable / mt6370_swreset_bmc sequence so
 * BMC RX stays awake and clean across PD 5V/9V transitions and cable replugs.
 */
int mt6370_tcpc_set_pd_rx_vendor(struct tcpci *tcpci, struct tcpci_data *data,
				 bool enable);

int mt6370_tcpc_set_pd_rx_vendor(struct tcpci *tcpci, struct tcpci_data *data,
				 bool enable)
{
	struct mt6370_priv *priv = container_of(data, struct mt6370_priv,
						tcpci_data);
	struct regmap *rmap = data->regmap;
	u16 clr = TCPC_ALERT_RX_STATUS | TCPC_ALERT_RX_HARD_RST |
		  TCPC_ALERT_RX_BUF_OVF;
	int ret;

	(void)tcpci;
	if (enable) {
		priv->pd_rx_en = true;
		ret = mt6370_tcpc_update_autoidle(priv);
		if (ret)
			return ret;
		ret = regmap_write(rmap, MT6370_REG_BMC_CTRL0, 0xCE);
		if (ret)
			return ret;
		return regmap_write(rmap, MT6370_REG_BMC_CTRL1, 0x54);
	}

	/* Disable RX: reset BMC RX state machine, double-clear 0x040C, restore idle */
	regmap_write(rmap, MT6370_REG_BMC_RESET, 0x00);
	usleep_range(1000, 1500);
	regmap_write(rmap, MT6370_REG_BMC_RESET, 0x01);

	regmap_raw_write(rmap, TCPC_ALERT, &clr, sizeof(clr));
	regmap_raw_write(rmap, TCPC_ALERT, &clr, sizeof(clr));

	regmap_write(rmap, MT6370_REG_BMC_CTRL0, 0x8C);
	regmap_write(rmap, MT6370_REG_BMC_CTRL1, 0x10);

	priv->pd_rx_en = false;
	return mt6370_tcpc_update_autoidle(priv);
}

static int mt6370_tcpc_set_vconn(struct tcpci *tcpci, struct tcpci_data *data,
				 bool enable)
{
	struct mt6370_priv *priv = container_of(data, struct mt6370_priv,
						tcpci_data);

	(void)tcpci;
	priv->vconn_en = enable;
	return mt6370_tcpc_update_autoidle(priv);
}

static int mt6370_tcpc_set_vbus(struct tcpci *tcpci, struct tcpci_data *data,
				bool source, bool sink)
{
	struct mt6370_priv *priv = container_of(data, struct mt6370_priv,
						tcpci_data);
	int ret;

	ret = regulator_is_enabled(priv->vbus);
	if (ret < 0)
		return ret;

	if (ret && !source)
		return regulator_disable(priv->vbus);

	if (!ret && source)
		return regulator_enable(priv->vbus);

	return 0;
}

static irqreturn_t mt6370_irq_handler(int irq, void *dev_id)
{
	struct mt6370_priv *priv = dev_id;
	struct regmap *rmap = priv->tcpci_data.regmap;
	u16 alert = 0;
	unsigned int status = 0, mt_int = 0;
	bool handled = false;
	irqreturn_t ret;

	if (!regmap_read(rmap, MT6370_REG_MT_INT, &mt_int) && mt_int) {
		regmap_write(rmap, MT6370_REG_MT_INT, mt_int);
		handled = true;
	}

	if (!regmap_raw_read(rmap, TCPC_ALERT, &alert, sizeof(alert)) &&
	    (alert & TCPC_ALERT_CC_STATUS)) {
		if (!regmap_read(rmap, TCPC_CC_STATUS, &status)) {
			if ((status & TCPC_CC_STATUS_TOGGLING) && !(status & 0x0f)) {
				u16 clr = TCPC_ALERT_CC_STATUS;

				regmap_raw_write(rmap, TCPC_ALERT, &clr, sizeof(clr));
				handled = true;
			} else {
				mt6370_tcpc_tune_bmc_rx(priv, (u8)status);
			}
		}
	}

	ret = tcpci_irq(priv->tcpci);
	return (ret == IRQ_HANDLED || handled) ? IRQ_HANDLED : IRQ_NONE;
}

static int mt6370_check_vendor_info(struct mt6370_priv *priv)
{
	struct regmap *regmap = priv->tcpci_data.regmap;
	u16 vid;
	int ret;

	ret = regmap_raw_read(regmap, TCPC_VENDOR_ID, &vid, sizeof(u16));
	if (ret)
		return ret;

	if (vid != MT6370_VENDOR_ID)
		return dev_err_probe(priv->dev, -ENODEV,
				     "Vendor ID not correct 0x%02x\n", vid);

	return 0;
}

static void mt6370_unregister_tcpci_port(void *tcpci)
{
	tcpci_unregister_port(tcpci);
}

static int mt6370_tcpc_probe(struct platform_device *pdev)
{
	struct mt6370_priv *priv;
	struct device *dev = &pdev->dev;
	int irq, ret;

	priv = devm_kzalloc(dev, sizeof(*priv), GFP_KERNEL);
	if (!priv)
		return -ENOMEM;

	priv->dev = dev;

	priv->tcpci_data.regmap = dev_get_regmap(dev->parent, NULL);
	if (!priv->tcpci_data.regmap)
		return dev_err_probe(dev, -ENODEV, "Failed to init regmap\n");

	ret = mt6370_check_vendor_info(priv);
	if (ret)
		return ret;

	irq = platform_get_irq(pdev, 0);
	if (irq < 0)
		return irq;

	/* Mask alerts while registering TCPC port */
	{
		u16 zero = 0;

		regmap_raw_write(priv->tcpci_data.regmap, TCPC_ALERT_MASK,
				 &zero, sizeof(zero));
	}

	/*
	 * Assign TCPCI feature and ops:
	 * - auto_discharge_disconnect = 0 (matches stock 4.19 & tcpci_rt1711h;
	 *   MT6371 lacks VBUS_SINK_DISCONNECT_THRESH 0x72 and auto-discharge
	 *   suppresses CC disconnect detection in tcpm.c).
	 * - TX_BUF_BYTE_x_hidden = 1 (matches stock atomic block write at 0x51).
	 */
	priv->tcpci_data.auto_discharge_disconnect = 0;
	priv->tcpci_data.TX_BUF_BYTE_x_hidden = 1;
	priv->tcpci_data.init = mt6370_tcpc_init;
	priv->tcpci_data.set_vconn = mt6370_tcpc_set_vconn;
	priv->tcpci_data.start_drp_toggling = mt6370_tcpc_start_drp_toggling;

	priv->vbus = devm_regulator_get_optional(dev, "vbus");
	if (!IS_ERR(priv->vbus))
		priv->tcpci_data.set_vbus = mt6370_tcpc_set_vbus;

	priv->tcpci = tcpci_register_port(dev, &priv->tcpci_data);
	if (IS_ERR(priv->tcpci))
		return dev_err_probe(dev, PTR_ERR(priv->tcpci),
				     "Failed to register tcpci port\n");

	ret = devm_add_action_or_reset(dev, mt6370_unregister_tcpci_port, priv->tcpci);
	if (ret)
		return ret;

	ret = devm_request_threaded_irq(dev, irq, NULL, mt6370_irq_handler,
					IRQF_ONESHOT, dev_name(dev), priv);
	if (ret)
		return dev_err_probe(dev, ret, "Failed to allocate irq\n");

	/* Re-enable alerts now that threaded IRQ handler is armed */
	{
		u16 alert_mask = TCPC_ALERT_TX_SUCCESS | TCPC_ALERT_TX_FAILED |
				 TCPC_ALERT_TX_DISCARDED | TCPC_ALERT_RX_STATUS |
				 TCPC_ALERT_RX_HARD_RST | TCPC_ALERT_CC_STATUS |
				 TCPC_ALERT_POWER_STATUS | TCPC_ALERT_RX_BUF_OVF |
				 TCPC_ALERT_FAULT;

		regmap_raw_write(priv->tcpci_data.regmap, TCPC_ALERT_MASK,
				 &alert_mask, sizeof(alert_mask));
	}

	device_init_wakeup(dev, true);
	dev_pm_set_wake_irq(dev, irq);

	return 0;
}

static void mt6370_tcpc_remove(struct platform_device *pdev)
{
	dev_pm_clear_wake_irq(&pdev->dev);
	device_init_wakeup(&pdev->dev, false);
}

static const struct of_device_id mt6370_tcpc_devid_table[] = {
	{ .compatible = "mediatek,mt6370-tcpc" },
	{}
};
MODULE_DEVICE_TABLE(of, mt6370_tcpc_devid_table);

static struct platform_driver mt6370_tcpc_driver = {
	.driver = {
		.name = "mt6370-tcpc",
		.of_match_table = mt6370_tcpc_devid_table,
	},
	.probe = mt6370_tcpc_probe,
	.remove = mt6370_tcpc_remove,
};
module_platform_driver(mt6370_tcpc_driver);

MODULE_AUTHOR("ChiYuan Huang <cy_huang@richtek.com>");
MODULE_DESCRIPTION("MT6370 USB Type-C Port Controller Interface Driver");
MODULE_LICENSE("GPL v2");
