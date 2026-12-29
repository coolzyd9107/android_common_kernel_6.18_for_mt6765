// SPDX-License-Identifier: GPL-2.0-only
/*
 * KeenPlus C4 (MT6762 / MT6765) Cooperative GPU DVFS & Cooling Driver.
 *
 * Binds /gpufreq ("mediatek,mt6765-gpufreq"), reads the SoC EFUSE segment code
 * via NVMEM (0x09 on C4 = MT6762 Helio P22: 400 / 500 / 650 MHz @ vcore 800mV),
 * delegates glitch-free MFGPLL switching & real HWAPM busy-time telemetry to
 * pvrsrvkm.ko (c4_pvr_set_freq / c4_pvr_get_stats), registers a Linux devfreq
 * device (simple_ondemand) + OF thermal cooling device (#cooling-cells = <2>),
 * and provides stock /proc/gpufreq procfs interfaces.
 */
#include <linux/devfreq.h>
#include <linux/devfreq_cooling.h>
#include <linux/ktime.h>
#include <linux/math64.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/nvmem-consumer.h>
#include <linux/of.h>
#include <linux/platform_device.h>
#include <linux/pm.h>
#include <linux/pm_opp.h>
#include <linux/proc_fs.h>
#include <linux/regulator/consumer.h>
#include <linux/seq_file.h>
#include <linux/slab.h>
#include <linux/thermal.h>
#include <linux/uaccess.h>

extern int c4_pvr_set_freq(unsigned long target_hz);
extern int c4_pvr_get_stats(u64 *busy_ns_out, unsigned long *rate_out,
			    bool *active_out);

#define C4_SAFE_VCORE_UV	800000U

struct c4_gpu_opp {
	unsigned long freq_hz;
	unsigned int volt_uv;
};

/* Stock C4 4.19.191 MT6762 (Helio P22, segment 0x09) table, ascending for devfreq */
static const struct c4_gpu_opp mt6762_opps[] = {
	{ 400000000UL, 800000U },
	{ 500000000UL, 800000U },
	{ 650000000UL, 800000U },
};

/* MT6765 (Helio P35) table, ascending for devfreq */
static const struct c4_gpu_opp mt6765_opps[] = {
	{ 400000000UL, 800000U },
	{ 500000000UL, 800000U },
	{ 680000000UL, 800000U },
};

struct c4_gpufreq {
	struct device *dev;
	struct regulator *vcore;

	const struct c4_gpu_opp *opps;
	size_t num_opps;
	u32 seg_code;

	struct mutex lock;
	bool suspended;
	unsigned long cur_freq_hz;
	unsigned long fixed_freq_hz;

	/* Real HWAPM busy-time delta tracking */
	u64 prev_busy_ns;
	u64 prev_wall_ns;
	bool stats_primed;
	unsigned long last_busy_pct;

	struct devfreq_dev_profile profile;
	struct devfreq_simple_ondemand_data ondemand_data;
	struct devfreq *df;
	struct thermal_cooling_device *cdev;
	struct proc_dir_entry *proc_dir;
};

static unsigned long c4_gpu_round_opp(struct c4_gpufreq *g, unsigned long freq_hz)
{
	size_t i;

	for (i = 0; i < g->num_opps; i++) {
		if (g->opps[i].freq_hz >= freq_hz)
			return g->opps[i].freq_hz;
	}
	return g->opps[g->num_opps - 1].freq_hz;
}

static int c4_gpu_set_freq_locked(struct c4_gpufreq *g, unsigned long target_hz)
{
	int ret;

	target_hz = c4_gpu_round_opp(g, target_hz);
	if (g->suspended)
		return 0;
	if (g->cur_freq_hz == target_hz)
		return 0;

	ret = c4_pvr_set_freq(target_hz);
	if (ret == -EAGAIN) {
		/* pvrsrvkm has not completed probe yet; wait quietly */
		return 0;
	}
	if (ret) {
		dev_warn_ratelimited(g->dev, "c4_pvr_set_freq(%lu) failed: %d\n",
				     target_hz, ret);
		return ret;
	}

	g->cur_freq_hz = target_hz;
	return 0;
}

static int c4_gpu_target(struct device *dev, unsigned long *freq, u32 flags)
{
	struct c4_gpufreq *g = dev_get_drvdata(dev);
	unsigned long target;
	int ret;

	if (!g)
		return -ENODEV;

	mutex_lock(&g->lock);
	if (g->fixed_freq_hz)
		target = g->fixed_freq_hz;
	else
		target = c4_gpu_round_opp(g, *freq);

	ret = c4_gpu_set_freq_locked(g, target);
	if (!ret)
		*freq = g->cur_freq_hz;
	mutex_unlock(&g->lock);
	return ret;
}

static int c4_gpu_get_cur_freq(struct device *dev, unsigned long *freq)
{
	struct c4_gpufreq *g = dev_get_drvdata(dev);

	if (!g)
		return -ENODEV;
	mutex_lock(&g->lock);
	*freq = g->cur_freq_hz;
	mutex_unlock(&g->lock);
	return 0;
}

static int c4_gpu_get_dev_status(struct device *dev,
				 struct devfreq_dev_status *stat)
{
	struct c4_gpufreq *g = dev_get_drvdata(dev);
	u64 busy_ns = 0, now_ns;
	unsigned long hw_rate = 0;
	bool active = false;
	unsigned long busy_pct = 0;
	int ret;

	stat->current_frequency = READ_ONCE(g->cur_freq_hz);
	stat->total_time = 100;

	if (READ_ONCE(g->suspended)) {
		stat->busy_time = 0;
		return 0;
	}

	if (READ_ONCE(g->fixed_freq_hz)) {
		stat->busy_time = 100;
		return 0;
	}

	ret = c4_pvr_get_stats(&busy_ns, &hw_rate, &active);
	if (ret) {
		/* pvrsrvkm not probed yet */
		stat->busy_time = 0;
		return 0;
	}

	now_ns = ktime_to_ns(ktime_get());
	mutex_lock(&g->lock);
	if (g->stats_primed && now_ns > g->prev_wall_ns) {
		u64 dt_ns = now_ns - g->prev_wall_ns;
		u64 db_ns = busy_ns >= g->prev_busy_ns ? (busy_ns - g->prev_busy_ns) : 0;

		if (db_ns > dt_ns)
			db_ns = dt_ns;
		busy_pct = (unsigned long)div64_u64(db_ns * 100ULL, dt_ns);
		if (busy_pct > 100)
			busy_pct = 100;
	} else {
		busy_pct = active ? 50 : 0;
		g->stats_primed = true;
	}
	g->prev_busy_ns = busy_ns;
	g->prev_wall_ns = now_ns;
	g->last_busy_pct = busy_pct;
	mutex_unlock(&g->lock);

	stat->busy_time = busy_pct;
	return 0;
}

/* /proc/gpufreq/gpufreq_opp_dump */
static int opp_dump_show(struct seq_file *m, void *v)
{
	struct c4_gpufreq *g = m->private;
	size_t i;

	for (i = 0; i < g->num_opps; i++) {
		size_t idx = g->num_opps - 1 - i;

		seq_printf(m, "[%zu] freq = %lu, volt = %u\n",
			   i, g->opps[idx].freq_hz / 1000UL,
			   g->opps[idx].volt_uv / 10U);
	}
	return 0;
}

static int opp_dump_open(struct inode *inode, struct file *file)
{
	return single_open(file, opp_dump_show, pde_data(inode));
}

static const struct proc_ops opp_dump_ops = {
	.proc_open	= opp_dump_open,
	.proc_read	= seq_read,
	.proc_lseek	= seq_lseek,
	.proc_release	= single_release,
};

/* /proc/gpufreq/gpufreq_var_dump */
static int var_dump_show(struct seq_file *m, void *v)
{
	struct c4_gpufreq *g = m->private;
	unsigned long cur_hz, fixed_hz, hw_rate = 0, busy_pct;
	u64 busy_ns = 0;
	bool active = false;
	int pvr_rc, vcore_uv = g->vcore ? regulator_get_voltage(g->vcore) : -1;

	mutex_lock(&g->lock);
	cur_hz = g->cur_freq_hz;
	fixed_hz = g->fixed_freq_hz;
	busy_pct = g->last_busy_pct;
	mutex_unlock(&g->lock);

	pvr_rc = c4_pvr_get_stats(&busy_ns, &hw_rate, &active);

	seq_printf(m, "g_cur_opp_freq = %lu kHz\n", cur_hz / 1000UL);
	seq_printf(m, "g_fixed_freq = %lu kHz\n", fixed_hz / 1000UL);
	seq_printf(m, "g_cur_vcore = %d uV\n", vcore_uv);
	seq_printf(m, "g_seg_code = 0x%x\n", g->seg_code);
	seq_printf(m, "g_pvr_ready = %d\n", pvr_rc == 0 ? 1 : 0);
	seq_printf(m, "g_hw_rate = %lu Hz\n", hw_rate);
	seq_printf(m, "g_hw_active = %d\n", active ? 1 : 0);
	seq_printf(m, "g_gpu_loading = %lu %%\n", busy_pct);
	seq_printf(m, "g_busy_ms = %llu\n", div_u64(busy_ns, 1000000ULL));
	return 0;
}

static int var_dump_open(struct inode *inode, struct file *file)
{
	return single_open(file, var_dump_show, pde_data(inode));
}

static const struct proc_ops var_dump_ops = {
	.proc_open	= var_dump_open,
	.proc_read	= seq_read,
	.proc_lseek	= seq_lseek,
	.proc_release	= single_release,
};

/* /proc/gpufreq/gpufreq_opp_freq (write kHz to pin, 0 to resume DVFS) */
static int opp_freq_show(struct seq_file *m, void *v)
{
	struct c4_gpufreq *g = m->private;
	unsigned long cur_hz, fixed_hz;

	mutex_lock(&g->lock);
	cur_hz = g->cur_freq_hz;
	fixed_hz = g->fixed_freq_hz;
	mutex_unlock(&g->lock);

	seq_printf(m, "cur_freq=%lu kHz fixed_freq=%lu kHz\n",
		   cur_hz / 1000UL, fixed_hz / 1000UL);
	return 0;
}

static int opp_freq_open(struct inode *inode, struct file *file)
{
	return single_open(file, opp_freq_show, pde_data(inode));
}

static ssize_t opp_freq_write(struct file *file, const char __user *ubuf,
			      size_t len, loff_t *ppos)
{
	struct c4_gpufreq *g = pde_data(file_inode(file));
	char kbuf[32];
	unsigned long khz;
	int ret;

	if (!len || len >= sizeof(kbuf))
		return -EINVAL;
	if (copy_from_user(kbuf, ubuf, len))
		return -EFAULT;
	kbuf[len] = '\0';

	ret = kstrtoul(strim(kbuf), 0, &khz);
	if (ret)
		return ret;

	mutex_lock(&g->lock);
	if (khz == 0) {
		g->fixed_freq_hz = 0;
	} else {
		unsigned long hz = c4_gpu_round_opp(g, khz * 1000UL);

		g->fixed_freq_hz = hz;
		ret = c4_gpu_set_freq_locked(g, hz);
	}
	mutex_unlock(&g->lock);

	return ret ? ret : len;
}

static const struct proc_ops opp_freq_ops = {
	.proc_open	= opp_freq_open,
	.proc_read	= seq_read,
	.proc_write	= opp_freq_write,
	.proc_lseek	= seq_lseek,
	.proc_release	= single_release,
};

static u32 c4_gpu_read_segment(struct device *dev)
{
	struct nvmem_cell *cell;
	void *buf;
	size_t len = 0;
	u32 seg = 0x09; /* Default to conservative MT6762 */

	cell = nvmem_cell_get(dev, "efuse_segment_cell");
	if (IS_ERR(cell))
		return seg;

	buf = nvmem_cell_read(cell, &len);
	nvmem_cell_put(cell);
	if (!IS_ERR(buf)) {
		if (len >= sizeof(u32))
			memcpy(&seg, buf, sizeof(u32));
		kfree(buf);
	}
	return seg;
}

static int c4_gpufreq_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct c4_gpufreq *g;
	size_t i;
	int ret;

	if (!of_machine_is_compatible("keenplus,c4"))
		return -ENODEV;

	g = devm_kzalloc(dev, sizeof(*g), GFP_KERNEL);
	if (!g)
		return -ENOMEM;

	g->dev = dev;
	mutex_init(&g->lock);
	platform_set_drvdata(pdev, g);

	g->vcore = devm_regulator_get_optional(dev, "vcore");
	if (IS_ERR(g->vcore))
		g->vcore = NULL;

	if (g->vcore) {
		int uv = regulator_get_voltage(g->vcore);

		if (uv > 0 && uv < (int)C4_SAFE_VCORE_UV) {
			dev_warn(dev, "vcore=%d uV < %u uV, clamping GPU to 400 MHz\n",
				 uv, C4_SAFE_VCORE_UV);
			g->opps = mt6762_opps;
			g->num_opps = 1;
		}
	}

	g->seg_code = c4_gpu_read_segment(dev);
	if (!g->opps) {
		if (g->seg_code == 0x01 || g->seg_code == 0x02 ||
		    g->seg_code == 0x06 || g->seg_code == 0x07) {
			g->opps = mt6765_opps;
			g->num_opps = ARRAY_SIZE(mt6765_opps);
		} else {
			g->opps = mt6762_opps;
			g->num_opps = ARRAY_SIZE(mt6762_opps);
		}
	}

	g->cur_freq_hz = g->opps[0].freq_hz; /* Matches PVR initial 400 MHz OPP */

	for (i = 0; i < g->num_opps; i++) {
		struct dev_pm_opp_data opp_data = {
			.freq = g->opps[i].freq_hz,
			.u_volt = g->opps[i].volt_uv,
		};

		ret = dev_pm_opp_add_dynamic(dev, &opp_data);
		if (ret && ret != -EEXIST)
			dev_warn(dev, "opp add %lu Hz failed: %d\n",
				 g->opps[i].freq_hz, ret);
	}

	g->profile.initial_freq = g->cur_freq_hz;
	g->profile.polling_ms = 50;
	g->profile.target = c4_gpu_target;
	g->profile.get_dev_status = c4_gpu_get_dev_status;
	g->profile.get_cur_freq = c4_gpu_get_cur_freq;

	g->ondemand_data.upthreshold = 40;
	g->ondemand_data.downdifferential = 10;

	g->df = devm_devfreq_add_device(dev, &g->profile,
					DEVFREQ_GOV_SIMPLE_ONDEMAND,
					&g->ondemand_data);
	if (IS_ERR(g->df)) {
		ret = PTR_ERR(g->df);
		dev_err(dev, "devm_devfreq_add_device failed: %d\n", ret);
		dev_pm_opp_remove_all_dynamic(dev);
		return ret;
	}

	g->cdev = of_devfreq_cooling_register(dev->of_node, g->df);
	if (IS_ERR(g->cdev)) {
		dev_warn(dev, "of_devfreq_cooling_register failed: %ld\n",
			 PTR_ERR(g->cdev));
		g->cdev = NULL;
	}

	g->proc_dir = proc_mkdir("gpufreq", NULL);
	if (g->proc_dir) {
		proc_create_data("gpufreq_opp_dump", 0444, g->proc_dir,
				 &opp_dump_ops, g);
		proc_create_data("gpufreq_var_dump", 0444, g->proc_dir,
				 &var_dump_ops, g);
		proc_create_data("gpufreq_opp_freq", 0664, g->proc_dir,
				 &opp_freq_ops, g);
	}

	dev_info(dev,
		 "C4 GPUFreq ready: seg=0x%x range=[%lu..%lu MHz] (%zu OPPs, cooperative PVR DVFS+cooling)\n",
		 g->seg_code,
		 g->opps[0].freq_hz / 1000000UL,
		 g->opps[g->num_opps - 1].freq_hz / 1000000UL,
		 g->num_opps);
	return 0;
}

static void c4_gpufreq_remove(struct platform_device *pdev)
{
	struct c4_gpufreq *g = platform_get_drvdata(pdev);

	if (!g)
		return;
	if (g->proc_dir)
		proc_remove(g->proc_dir);
	if (g->cdev)
		devfreq_cooling_unregister(g->cdev);
	dev_pm_opp_remove_all_dynamic(g->dev);
}

static int c4_gpufreq_suspend(struct device *dev)
{
	struct c4_gpufreq *g = dev_get_drvdata(dev);

	mutex_lock(&g->lock);
	g->suspended = true;
	g->stats_primed = false;
	mutex_unlock(&g->lock);
	return 0;
}

static int c4_gpufreq_resume(struct device *dev)
{
	struct c4_gpufreq *g = dev_get_drvdata(dev);

	mutex_lock(&g->lock);
	g->suspended = false;
	g->stats_primed = false;
	mutex_unlock(&g->lock);
	return 0;
}

static DEFINE_SIMPLE_DEV_PM_OPS(c4_gpufreq_pm_ops,
				c4_gpufreq_suspend, c4_gpufreq_resume);

static const struct of_device_id c4_gpufreq_of_match[] = {
	{ .compatible = "mediatek,mt6765-gpufreq" },
	{ }
};
MODULE_DEVICE_TABLE(of, c4_gpufreq_of_match);

static struct platform_driver c4_gpufreq_driver = {
	.probe = c4_gpufreq_probe,
	.remove = c4_gpufreq_remove,
	.driver = {
		.name = "c4-gpufreq",
		.of_match_table = c4_gpufreq_of_match,
		.pm = pm_sleep_ptr(&c4_gpufreq_pm_ops),
	},
};
module_platform_driver(c4_gpufreq_driver);

MODULE_DESCRIPTION("KeenPlus C4 MT6762/MT6765 Cooperative GPU DVFS & Cooling Driver");
MODULE_LICENSE("GPL");
