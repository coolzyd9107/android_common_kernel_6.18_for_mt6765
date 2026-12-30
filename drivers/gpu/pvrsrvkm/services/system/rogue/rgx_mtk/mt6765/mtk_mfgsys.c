// SPDX-License-Identifier: GPL-2.0-only
#include <linux/clk.h>
#include <linux/clk-provider.h>
#include <linux/dma-mapping.h>
#include <linux/iommu.h>
#include <linux/irq.h>
#include <linux/of.h>
#include <linux/of_address.h>
#include <linux/of_irq.h>
#include <linux/platform_device.h>
#include <linux/pm_opp.h>
#include <linux/regulator/consumer.h>
#include <dt-bindings/clock/mt6765-clk.h>

#include "mtk_mfgsys.h"
#include "pvr_drv.h"
#include <linux/export.h>
#include "sysinfo.h"
#include "power.h"

#include <linux/of_platform.h>
#include <linux/platform_device.h>
#include <linux/regulator/consumer.h>
#include <linux/mfd/syscon.h>
#include <linux/regmap.h>
#include <linux/delay.h>
struct board {
	struct mutex lock;
	void __iomem *regs;
	bool active, fault, verified, ready;
	unsigned int count;
	unsigned long cur_rate;
	u64 busy_ns, last_ts_ns;
	struct _PVRSRV_DEVICE_NODE_ *dev_node;
	RGX_TIMING_INFORMATION *timing;
	void __iomem *cfg;
	u32 mismatch;
	bool hold, protected_off;
	struct regmap *spm, *infra, *top, *ap;
	struct clk *mux, *main, *sub, *pll;
	struct regulator *rail;
};
static struct regmap *checked(const char *path, const char *compatible,
			      unsigned long base, unsigned int size)
{
	struct device_node *np = of_find_node_by_path(path);
	struct resource r;
	struct regmap *m = NULL;
	if (np && of_device_is_compatible(np,compatible) &&
	    of_device_is_compatible(np,"syscon") && of_device_is_available(np) &&
	    !of_address_to_resource(np,0,&r) && r.start == base && resource_size(&r)==size &&
	    !of_property_present(np,"clocks") && !of_property_present(np,"resets"))
		m = syscon_node_to_regmap(np);
	of_node_put(np);
	return IS_ERR_OR_NULL(m) ? NULL : m;
}
static bool raw_is(struct regmap *m, u32 reg, u32 mask, u32 expected)
{
	u32 v;
	return !regmap_read(m, reg, &v) && (v & mask) == expected;
}
static bool cold(struct board *b)
{
	return raw_is(b->spm,0x180,0x800090,0) && raw_is(b->spm,0x184,0x800090,0) &&
		raw_is(b->spm,0x334,0x1f,0x12) && raw_is(b->spm,0x338,0x111f,0x1112) &&
		raw_is(b->spm,0x34c,0x111f,0x1112) && raw_is(b->infra,0x228,0x2600000,b->protected_off ? 0x2600000 : 0);
}
static bool sub_selected(struct board *b)
{
	return clk_is_match(clk_get_parent(b->mux), b->sub) &&
	       raw_is(b->top,0x50,0x83,0) && clk_get_rate(b->mux)==26000000;
}
static int sample(struct board *b, struct clk *src, unsigned long rate, u32 word, bool running)
{
	u32 cfg, pcw, en, pwr;
	int uv;
	bool off = cold(b);
	if (regmap_read(b->ap,0x250,&pcw) || regmap_read(b->top,0x50,&cfg) ||
	    regmap_read(b->ap,0x24c,&en) || regmap_read(b->ap,0x258,&pwr))
		return -EIO;
	uv = regulator_get_voltage(b->rail);
	pr_notice("sample off=%d sel=%x pcw=%x en=%x pwr=%x Hz=%lu uv=%d\n",
		off, cfg&0x83, pcw&0x073fffff, en&1, pwr&3, clk_get_rate(b->mux), uv);
	if (!off || uv!=800000 || regulator_is_enabled(b->rail)!=1 ||
	    (cfg&0x83)!=(src==b->main) || (pcw&0x073fffff)!=word ||
	    !clk_is_match(clk_get_parent(b->mux),src) || clk_get_rate(b->mux)!=rate ||
	    (running && (!(en&1) || (pwr&3)!=1 || !__clk_is_enabled(b->mux) ||
			  !clk_hw_is_prepared(__clk_get_hw(b->pll)))))
		return -ERANGE;
	return 0;
}
/* This board already reads 800 mV. Only register a consumer floor if
 * the regulator core can do so without changing the hardware selector. */
static int no_change(struct notifier_block *block, unsigned long event, void *data)
{
	return event & REGULATOR_EVENT_PRE_VOLTAGE_CHANGE ? NOTIFY_BAD : NOTIFY_DONE;
}
static struct notifier_block veto = { .notifier_call = no_change };
static int vote(struct board *b)
{
	int err, ret;
	if (regulator_get_voltage(b->rail)!=800000 || regulator_is_enabled(b->rail)!=1)
		return -ERANGE;
	err = regulator_register_notifier(b->rail,&veto);
	if (err)
		return err;
	err = regulator_set_voltage(b->rail,800000,1312500);
	ret = regulator_unregister_notifier(b->rail,&veto);
	pr_notice("floor request rc=%d notifier_remove=%d uv=%d\n",err,ret,regulator_get_voltage(b->rail));
	return err ?: ret;
}
static int constraints(struct board *b)
{
	unsigned long rate = clk_get_rate(b->mux);
	return (regulator_get_voltage(b->rail) >= 800000 && regulator_is_enabled(b->rail) == 1 &&
		clk_is_match(clk_get_parent(b->mux), b->main) &&
		rate >= 390000000UL && rate <= 900000000UL &&
		raw_is(b->top, 0x50, 0x83, 1) &&
		raw_is(b->ap, 0x24c, 1, 1) && raw_is(b->ap, 0x258, 3, 1)) ? 0 : -EHOSTDOWN;
}
#include "domains.h"
static bool c4_gpufreq_node_ok(void)
{
	struct device_node *n = of_find_node_by_path("/gpufreq");
	struct platform_device *dev;
	bool ok = false;
	if (!n || !of_device_is_available(n) ||
	    !of_device_is_compatible(n, "mediatek,mt6765-gpufreq") ||
	    of_property_present(n, "power-domains"))
		goto done;
	dev = of_find_device_by_node(n);
	if (dev) {
		struct device_driver *drv = READ_ONCE(dev->dev.driver);
		ok = !drv || !strcmp(drv->name, "c4-gpufreq");
		put_device(&dev->dev);
	}
done:
	of_node_put(n);
	return ok;
}
static bool unused_node(const char *path,const char *match)
{
	struct device_node *n=of_find_node_by_path(path);
	struct platform_device *dev;
	bool ok=false;
	if (!n || !of_device_is_compatible(n,match) || of_property_present(n,"power-domains"))
		goto done;
	dev=of_find_device_by_node(n);
	if (dev) {
		ok=!device_is_bound(&dev->dev) && !READ_ONCE(dev->dev.driver);
		put_device(&dev->dev);
	}
done:
	of_node_put(n);
	return ok;
}
#include "cycle.h"
// SPDX-License-Identifier: GPL-2.0-only
/* DDK calls pre and post in that order under its power lock. Only a
 * successful firmware power-off (or the probe-only BVNC path) permits
 * pre-OFF here. The physical CORE0 state is owned by HWAPM. */
static int switch_device(struct board *b, bool on)
{
	int rc;
	u32 initial;
	if (!b || !b->ready)
		return -ENODEV;
	mutex_lock(&b->lock);
	if (b->fault) { rc=-EIO; goto done; }
	if (on==b->active) { rc=0; goto done; }
	initial=b->protected_off?PROTECT:0;
	if (on) {
		rc=inspect(b,0,initial);
		if (!rc) rc=switch_pair(b,false,true);
		if (!rc) rc=inspect(b,1,initial);
		if (!rc) rc=switch_pair(b,true,true);
		if (!rc) rc=auto_init(b);
		if (!rc && b->mismatch) rc=-EIO;
		if (!rc && !b->verified) {
			u64 id=readq(b->regs+0x20);
			pr_notice("C4-PVR hardware BVNC %llu.%llu.%llu.%llu\n",
				id>>48,(id>>32)&65535,(id>>16)&65535,id&65535);
			if (id!=0x0016005700680012ULL) rc=-ENODEV;
			else b->verified=true;
		}
	} else {
		rc=until(b,b->spm,STA_A,CORE_BIT,0);
		if (!rc) rc=inspect(b,2,0);
		if (!rc) rc=switch_pair(b,true,false);
		if (!rc) rc=inspect(b,1,PROTECT);
		if (!rc) rc=switch_pair(b,false,false);
		if (!rc) rc=inspect(b,0,PROTECT);
		if (!rc) b->protected_off=true;
	}
	if (rc) {
		b->fault=true;
		pr_err("C4-PVR power %d error=%d, no further transitions\n",on,rc);
	} else {
		u64 now = ktime_to_ns(ktime_get());
		if (on) {
			b->last_ts_ns = now;
		} else {
			if (b->last_ts_ns && now > b->last_ts_ns)
				b->busy_ns += now - b->last_ts_ns;
			b->last_ts_ns = now;
		}
		b->active=on;
		if (++b->count<=6) pr_notice("C4-PVR power %d count=%u\n",on,b->count);
	}
done:
	mutex_unlock(&b->lock);
	return rc;
}
static void c4_release(void *data)
{
	struct board *b=data;
	if (b->fault || b->active) {
		pr_err("C4-PVR unresolved state, retaining supplies through reboot\n");
		return;
	}
	if (b->ready) {
		b->ready=false;
		if (clk_set_parent(b->mux,b->sub) || !sub_selected(b) ||
		    clk_set_rate(b->main,460000000) || clk_set_parent(b->mux,b->main))
			pr_err("C4-PVR standby clock restore failed\n");
		clk_rate_exclusive_put(b->main);
		clk_rate_exclusive_put(b->mux);
		clk_disable_unprepare(b->mux);
		clk_disable_unprepare(b->main);
	}
	if (!IS_ERR_OR_NULL(b->sub)) clk_put(b->sub);
	if (!IS_ERR_OR_NULL(b->main)) clk_put(b->main);
	if (!IS_ERR_OR_NULL(b->mux)) clk_put(b->mux);
	if (!IS_ERR_OR_NULL(b->rail)) regulator_put(b->rail);
}
static int board_setup(struct device *dev,struct board *b)
{
	struct device_node *np, *supply;
	struct platform_device *p;
	struct resource r;
	const char *name;
	int rc=-ENODEV;
	mutex_init(&b->lock);
	if (devm_add_action_or_reset(dev,c4_release,b))
		return -ENOMEM;
	np=of_find_node_by_path("/mfg_cfg@13ffe000");
	if (!np || !of_device_is_compatible(np,"mediatek,mfgcfg") ||
	    !of_device_is_available(np) || of_property_present(np,"clocks") ||
	    of_property_present(np,"resets") || of_address_to_resource(np,0,&r) ||
	    r.start!=0x13ffe000 || resource_size(&r)!=SZ_4K)
		goto drop_np;
	b->cfg=devm_ioremap_resource(dev,&r);
	if (IS_ERR(b->cfg)) {rc=PTR_ERR(b->cfg);goto drop_np;}
	of_node_put(np);
	np=of_find_node_by_path("/gpufreq");
	if (!np || !of_device_is_available(np) || !of_device_is_compatible(np,"mediatek,mt6765-gpufreq"))
		goto drop_np;
	supply=of_parse_phandle(np,"vcore-supply",0);
	if (!supply || of_property_read_string(supply,"regulator-name",&name) ||
	    strcmp(name,"vcore") || !of_property_present(supply,"regulator-always-on")) {
		of_node_put(supply);
		goto drop_np;
	}
	of_node_put(supply);
	p=of_find_device_by_node(np);
	if (!p) goto drop_np;
	b->rail=regulator_get_optional(&p->dev,"vcore");
	put_device(&p->dev);
	if (IS_ERR(b->rail)) {rc=PTR_ERR(b->rail);goto drop_np;}
	b->mux=of_clk_get_by_name(np,"clk_mux");
	b->main=of_clk_get_by_name(np,"clk_main_parent");
	b->sub=of_clk_get_by_name(np,"clk_sub_parent");
	if (IS_ERR_OR_NULL(b->mux)||IS_ERR_OR_NULL(b->main)||IS_ERR_OR_NULL(b->sub))
		goto drop_np;
	b->pll=clk_get_parent(b->main);
	if (!b->pll || strcmp(__clk_get_name(b->pll),"mfgpll") ||
	    strcmp(__clk_get_name(b->main),"mfgpll_ck") || strcmp(__clk_get_name(b->sub),"clk26m") ||
	    strcmp(__clk_get_name(b->mux),"mfg_sel"))
		goto drop_np;
	b->ap=checked("/apmixed@1000c000","mediatek,mt6765-apmixedsys",0x1000c000,0xe00);
	b->top=checked("/topckgen@10000000","mediatek,mt6765-topckgen",0x10000000,SZ_4K);
	b->spm=checked("/sleep@10006000","mediatek,sleep",0x10006000,SZ_4K);
	b->infra=checked("/infracfg_ao@10001000","mediatek,mt6765-infracfg",0x10001000,SZ_4K);
	if (b->ap && b->top && b->spm && b->infra)
		rc=cycle(b);
drop_np:
	of_node_put(np);
	return rc;
}
struct c4_pvr_resources { struct board b; };
int c4_pvr_recheck(struct device *dev,const struct c4_pvr_resources *res)
{
	struct board *b;
	int rc;
	if (!res) return -ENODEV;
	b=(struct board *)&res->b;
	mutex_lock(&b->lock);
	rc=(!b->ready || b->fault || !b->verified)?-ENODEV:constraints(b);
	mutex_unlock(&b->lock);
	return rc;
}
static bool c4_window(struct device_node *np, u64 start, u64 size)
{
	struct resource res;

	return np && of_property_count_u32_elems(np, "reg") == 4 &&
	       !of_address_to_resource(np, 0, &res) &&
	       res.start == start && resource_size(&res) == size;
}

static int c4_reject(int error, const char *why)
{
	pr_err("C4-PVR: %s\n", why);
	return error;
}

static int c4_check_node(struct device_node *np)
{
	struct device_node *irq_parent;
	u32 irq[3], rate;
	bool valid_irq;

	if (!np || !of_device_is_available(np) || !of_device_is_compatible(np, SYS_RGX_OF_COMPATIBLE))
		return -ENODEV;

	if (of_property_present(np, "assigned-clocks") ||
	    of_property_present(np, "assigned-clock-rates-u64") ||
	    of_property_present(np, "assigned-clock-rates") ||
	    of_property_present(np, "assigned-clock-parents") ||
	    of_property_present(np, "iommus") || of_property_present(np, "dma-ranges") ||
	    of_property_present(np, "dma-coherent") || of_property_present(np, "interrupts-extended"))
		return c4_reject(-EINVAL, "unsupported clock, DMA or IRQ overrides");

	if (!c4_window(np, 0x13000000, SZ_512K) ||
	    of_property_count_u32_elems(np, "interrupts") != 3 ||
	    of_property_read_u32_array(np, "interrupts", irq, 3) ||
	    irq[0] != 0 || irq[1] != 259 || irq[2] != IRQ_TYPE_LEVEL_LOW ||
	    of_property_count_strings(np, "interrupt-names") != 1 ||
	    of_property_match_string(np, "interrupt-names", "RGX") != 0)
		return c4_reject(-EINVAL, "missing or inconsistent RGX resources");

	if (of_property_present(np,"power-domains") || of_property_present(np,"clocks") ||
	    of_property_present(np,"operating-points-v2") || of_property_present(np,"resets"))
		return c4_reject(-EINVAL,"unexpected generic power or clock consumer");
	irq_parent = of_irq_find_parent(np);
	valid_irq = irq_parent && of_device_is_available(irq_parent) &&
		    of_device_is_compatible(irq_parent, "mediatek,mt6765-sysirq");
	of_node_put(irq_parent);
	if (!valid_irq)
		return c4_reject(-EINVAL, "unverified interrupt controller");

	if (of_property_read_u32(np,"clock-frequency",&rate) || rate!=570000000 ||
	    !of_machine_is_compatible("mediatek,mt6762") ||
	    !unused_node("/scpsys@10001000","mediatek,mt6765-scpsys") ||
	    !c4_gpufreq_node_ok() ||
	    !unused_node("/mfg_cfg@13ffe000","mediatek,mfgcfg"))
		return c4_reject(-EINVAL,"incompatible C4 resources");
	/* 570 MHz identifies the unmodified board description only.
	 * The runtime OPP is the stock 400 MHz point validated in R38-R40. */
	return 0;
}

/* Early rejection matters. The platform bus attaches a power domain and
 * applies assigned clocks before a platform driver's probe callback.
 */
int c4_pvr_preflight(void)
{
	struct device_node *np;
	int found = 0;
	int ret;

	if (!of_machine_is_compatible("keenplus,c4") ||
	    !of_machine_is_compatible("mediatek,mt6765"))
		return c4_reject(-ENODEV, "unsupported board");

	for_each_compatible_node(np, NULL, SYS_RGX_OF_COMPATIBLE) {
		ret = c4_check_node(np);
		if (ret || found) {
			of_node_put(np);
			return ret ? ret : c4_reject(-EINVAL, "duplicate GPU node");
		}
		found++;
	}
	if (found != 1)
		return -ENODEV;
	return unused_node("/mfg_doma@13000000","mediatek,doma") ? 0 : -EBUSY;
}
int c4_pvr_prepare(struct platform_device *pdev, struct c4_pvr_resources **result)
{
	struct device *dev = &pdev->dev;
	struct c4_pvr_resources *res;
	struct resource *window;
	int ret;

	ret = c4_check_node(dev->of_node);
	if (ret)
		return ret;
	if (dev->pm_domain)
		return dev_err_probe(dev, -EBUSY, "foreign PM domain\n");

	window = platform_get_resource(pdev, IORESOURCE_MEM, 0);
	if (!window || window->start != 0x13000000 || resource_size(window) != SZ_512K)
		return -EINVAL;
	if (!devm_request_mem_region(dev, window->start, resource_size(window), dev_name(dev)))
		return -EBUSY;
	ret = platform_get_irq_byname(pdev, "RGX");
	if (ret < 0)
		return ret;
	if (irq_get_trigger_type(ret) != IRQ_TYPE_LEVEL_LOW)
		return -EINVAL;

	/* The MT6765 DDK directly shares CPU physical addresses with the GPU. */
	if (dev->dma_range_map || iommu_get_domain_for_dev(dev) ||
	    !dev->dma_mask || (dev->bus_dma_limit && dev->bus_dma_limit < DMA_BIT_MASK(32)) ||
	    dma_get_required_mask(dev) > DMA_BIT_MASK(32))
		return dev_err_probe(dev, -ERANGE, "non-identity or excessive DMA range\n");
	ret = dma_set_mask(dev, DMA_BIT_MASK(32));
	if (ret)
		return dev_err_probe(dev, ret, "32-bit streaming DMA unavailable\n");
	ret = dma_set_coherent_mask(dev, DMA_BIT_MASK(32));
	if (ret || *dev->dma_mask != DMA_BIT_MASK(32) || dev->coherent_dma_mask != DMA_BIT_MASK(32))
		return dev_err_probe(dev, ret ? ret : -ERANGE, "32-bit DMA unavailable\n");

	res = devm_kzalloc(dev, sizeof(*res), GFP_KERNEL);
	if (!res)
		return -ENOMEM;
	res->b.regs=devm_ioremap(dev,window->start,SZ_4K);
	if (!res->b.regs)
		return -ENOMEM;
	ret=board_setup(dev,&res->b);
	if (ret)
		return dev_err_probe(dev,ret,"C4-PVR clock and supply setup failed\n");
	/* Match original MTKRGXDeviceInit: validate the powered register
	 * window on both sides of the first auto power management cycle. */
	ret=switch_device(&res->b,true);
	if (!ret)
		ret=switch_device(&res->b,false);
	if (ret)
		return dev_err_probe(dev,ret,"C4-PVR probe cycle failed\n");
	*result=res;
	return 0;
}
PVRSRV_ERROR MTKMFGSystemInit(void)
{
	return PVRSRV_OK;
}

void MTKMFGSystemDeInit(void)
{
}

void MTKFWDump(void)
{
}

PVRSRV_ERROR MTKDevPrePowerState(IMG_HANDLE hSysData,
				 PVRSRV_DEV_POWER_STATE eNewPowerState,
				 PVRSRV_DEV_POWER_STATE eCurrentPowerState,
				 IMG_BOOL bForced)
{
	struct c4_pvr_resources *res=hSysData;
	if (!res) return PVRSRV_ERROR_DEVICE_POWER_CHANGE_DENIED;
	if (eNewPowerState==PVRSRV_DEV_POWER_STATE_OFF && eCurrentPowerState==PVRSRV_DEV_POWER_STATE_ON &&
	    switch_device(&res->b,false)) return PVRSRV_ERROR_DEVICE_POWER_CHANGE_DENIED;
	return PVRSRV_OK;
}
PVRSRV_ERROR MTKDevPostPowerState(IMG_HANDLE hSysData,
				  PVRSRV_DEV_POWER_STATE eNewPowerState,
				  PVRSRV_DEV_POWER_STATE eCurrentPowerState,
				  IMG_BOOL bForced)
{
	struct c4_pvr_resources *res=hSysData;
	if (!res) return PVRSRV_ERROR_DEVICE_POWER_CHANGE_DENIED;
	if (eNewPowerState==PVRSRV_DEV_POWER_STATE_ON && eCurrentPowerState==PVRSRV_DEV_POWER_STATE_OFF &&
	    switch_device(&res->b,true)) return PVRSRV_ERROR_DEVICE_POWER_CHANGE_DENIED;
	return PVRSRV_OK;
}

PVRSRV_ERROR MTKSystemPrePowerState(PVRSRV_SYS_POWER_STATE eNewPowerState)
{
	return PVRSRV_OK;
}

PVRSRV_ERROR MTKSystemPostPowerState(PVRSRV_SYS_POWER_STATE eNewPowerState)
{
	return PVRSRV_OK;
}

PVRSRV_ERROR MTKRGXDeviceInit(PVRSRV_DEVICE_CONFIG *config)
{
	struct device *dev = config->pvOSDevice;
	struct drm_device *drm = dev_get_drvdata(dev);
	struct pvr_drm_private *priv = drm->dev_private;
	RGX_DATA *rgx = config->hDevData;

	if (!rgx || !rgx->psRGXTimingInfo || c4_pvr_recheck(dev, priv->c4))
		return PVRSRV_ERROR_INIT_FAILURE;
	config->hSysData = priv->c4;
	priv->c4->b.timing = rgx->psRGXTimingInfo;
	priv->c4->b.cur_rate = clk_get_rate(priv->c4->b.mux) ?: 400000000UL;
	rgx->psRGXTimingInfo->ui32CoreClockSpeed = (IMG_UINT32)priv->c4->b.cur_rate;
	return PVRSRV_OK;
}

void MTKRGXDeviceDeInit(PVRSRV_DEVICE_CONFIG *config)
{
	/* Device-managed resources outlive DDK teardown. */
	config->hSysData = NULL;
}


static DEFINE_MUTEX(c4_dvfs_bind_lock);
static struct c4_pvr_resources *g_c4_pvr_res;

void c4_pvr_dvfs_bind(struct c4_pvr_resources *res,
		      struct _PVRSRV_DEVICE_NODE_ *dev_node)
{
	if (!res || !dev_node)
		return;
	mutex_lock(&c4_dvfs_bind_lock);
	res->b.dev_node = dev_node;
	g_c4_pvr_res = res;
	mutex_unlock(&c4_dvfs_bind_lock);
	pr_notice("C4-PVR cooperative DVFS/OC ready (cur=%lu Hz, max=900 MHz)\n",
		  res->b.cur_rate);
}

void c4_pvr_dvfs_unbind(struct c4_pvr_resources *res)
{
	mutex_lock(&c4_dvfs_bind_lock);
	if (g_c4_pvr_res == res)
		g_c4_pvr_res = NULL;
	if (res)
		res->b.dev_node = NULL;
	mutex_unlock(&c4_dvfs_bind_lock);
}

int c4_pvr_set_freq(unsigned long target_hz);
int c4_pvr_set_freq(unsigned long target_hz)
{
	struct c4_pvr_resources *res;
	struct board *b;
	int rc = 0;

	if (target_hz < 395000000UL || target_hz > 900000000UL)
		return -EINVAL;

	mutex_lock(&c4_dvfs_bind_lock);
	res = g_c4_pvr_res;
	if (!res || !res->b.dev_node) {
		mutex_unlock(&c4_dvfs_bind_lock);
		return -EAGAIN;
	}
	b = &res->b;

	/* Lock hierarchy: c4_dvfs_bind_lock -> PVRSRVPowerLock -> b->lock */
	if (PVRSRVDevicePreClockSpeedChange(b->dev_node, IMG_FALSE, NULL) != PVRSRV_OK) {
		mutex_unlock(&c4_dvfs_bind_lock);
		return -EBUSY;
	}

	mutex_lock(&b->lock);
	if (!b->ready || b->fault || !b->verified) {
		rc = -ENODEV;
	} else if (regulator_get_voltage(b->rail) < 800000 ||
		   regulator_is_enabled(b->rail) != 1) {
		rc = -ERANGE;
	} else if (b->cur_rate &&
		   ((b->cur_rate > target_hz ? b->cur_rate - target_hz :
		     target_hz - b->cur_rate) < 1000000UL)) {
		rc = 0;
	} else {
		int r2;
		unsigned long actual;

		rc = clk_set_parent(b->mux, b->sub);
		if (!rc && !sub_selected(b))
			rc = -EIO;
		if (!rc)
			rc = clk_set_rate(b->main, target_hz);
		r2 = clk_set_parent(b->mux, b->main);
		if (!rc)
			rc = r2;
		if (!rc) {
			actual = clk_get_rate(b->mux);
			b->cur_rate = actual;
			if (b->timing)
				b->timing->ui32CoreClockSpeed = (IMG_UINT32)actual;
			if ((actual > target_hz ? actual - target_hz :
			     target_hz - actual) > 2000000UL) {
				unsigned int con1 = 0;

				regmap_read(b->ap, 0x250, &con1);
				pr_warn_ratelimited("C4-PVR MFGPLL rejected %lu Hz (hw=%lu Hz, con1=0x%08x)\n",
						    target_hz, actual, con1);
				rc = -ERANGE;
			}
		}
	}
	mutex_unlock(&b->lock);

	PVRSRVDevicePostClockSpeedChange(b->dev_node, IMG_FALSE, NULL);
	mutex_unlock(&c4_dvfs_bind_lock);
	return rc;
}
EXPORT_SYMBOL_GPL(c4_pvr_set_freq);

int c4_pvr_get_stats(u64 *busy_ns_out, unsigned long *rate_out, bool *active_out);
int c4_pvr_get_stats(u64 *busy_ns_out, unsigned long *rate_out, bool *active_out)
{
	struct c4_pvr_resources *res;
	struct board *b;

	mutex_lock(&c4_dvfs_bind_lock);
	res = g_c4_pvr_res;
	if (!res) {
		mutex_unlock(&c4_dvfs_bind_lock);
		return -EAGAIN;
	}
	b = &res->b;
	mutex_lock(&b->lock);
	if (b->active) {
		u64 now = ktime_to_ns(ktime_get());
		if (b->last_ts_ns && now > b->last_ts_ns)
			b->busy_ns += now - b->last_ts_ns;
		b->last_ts_ns = now;
	}
	if (busy_ns_out)
		*busy_ns_out = b->busy_ns;
	if (rate_out)
		*rate_out = b->cur_rate ?: clk_get_rate(b->mux);
	if (active_out)
		*active_out = b->active;
	mutex_unlock(&b->lock);
	mutex_unlock(&c4_dvfs_bind_lock);
	return 0;
}
EXPORT_SYMBOL_GPL(c4_pvr_get_stats);

bool (*mtk_get_gpu_memory_usage_fp)(unsigned int *pMemUsage);
bool (*mtk_dump_gpu_memory_usage_fp)(void);
