// SPDX-License-Identifier: GPL-2.0-only
/*
 * KeenPlus C4 (MT6762 / MT6765) Cooperative GPU DVFS, Overclock & Cooling Driver.
 *
 * Binds /gpufreq ("mediatek,mt6765-gpufreq"), delegates glitch-free MFGPLL
 * switching & real HWAPM busy-time telemetry to pvrsrvkm.ko, sequences
 * vsram_others >= vcore + 100 mV (with vcore strictly in [800..900 mV]) for
 * overclock OPPs above 680 MHz, registers a responsive Linux devfreq device
 * (16 ms polling, upthreshold 20% for Android 17 blur) + OF thermal cooling
 * device (#cooling-cells = <2>), and exports c4_gpufreq_boost() for zero-lag
 * touch/UI GPU boost from c4-perfmgr.ko.
 */
#include <linux/delay.h>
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
#include <linux/pm_qos.h>
#include <linux/proc_fs.h>
#include <linux/regulator/consumer.h>
#include <linux/seq_file.h>
#include <linux/slab.h>
#include <linux/spinlock.h>
#include <linux/thermal.h>
#include <linux/uaccess.h>
#include <linux/workqueue.h>

extern int c4_pvr_set_freq(unsigned long target_hz);
extern int c4_pvr_get_stats(u64 *busy_ns_out, unsigned long *rate_out,
			    bool *active_out);

#define C4_GPU_MIN_VCORE_UV	800000U
#define C4_GPU_MAX_VCORE_UV	900000U
#define C4_GPU_MIN_VSRAM_UV	900000U
#define C4_GPU_MAX_VSRAM_UV	1000000U
#define C4_GPU_VSRAM_DIFF_UV	100000U

/* Default runtime max frequency cap in kHz (verified C4 MT6762 HW max = 680 MHz) */
static unsigned int gpu_max_khz = 750000;
module_param(gpu_max_khz, uint, 0644);
MODULE_PARM_DESC(gpu_max_khz, "Default dynamic GPU max frequency cap in kHz");

struct c4_gpu_opp {
	unsigned long freq_hz;
	unsigned int volt_uv;
};

/* C4 MT6762 (seg_code 0x09) verified OC table: APMIXEDSYS EFUSE max = 682 MHz */
static const struct c4_gpu_opp c4_mt6762_oc_opps[] = {
	{ 400000000UL, 800000U },
	{ 500000000UL, 800000U },
	{ 650000000UL, 800000U },
	{ 680000000UL, 800000U },
};

/* MT6765 / Helio P35 / G35 extended OC table (up to 750 MHz with dual-rail stepping) */
static const struct c4_gpu_opp c4_mt6765_oc_opps[] = {
	{ 400000000UL, 800000U },
	{ 500000000UL, 800000U },
	{ 650000000UL, 800000U },
	{ 680000000UL, 800000U },
	{ 720000000UL, 825000U },
	{ 750000000UL, 850000U },
};

struct c4_gpufreq {
	struct device *dev;
	struct regulator *vcore;
	struct regulator *vsram_others;
	bool dual_rail_ready;

	const struct c4_gpu_opp *opps;
	size_t num_opps;
	u32 seg_code;

	struct mutex lock;
	bool suspended;
	unsigned long cur_freq_hz;
	unsigned long fixed_freq_hz;
	unsigned long max_freq_hz;
	int cur_vcore_uv;
	int cur_vsram_uv;

	/* Touch / UI immediate GPU boost state */
	bool boost_active;
	unsigned int boost_dur_ms;
	u64 boost_count;
	struct work_struct boost_on_work;
	struct delayed_work boost_off_work;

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

static DEFINE_SPINLOCK(c4_gpu_boost_lock);
static struct c4_gpufreq *g_c4_gpu;

static const struct c4_gpu_opp *c4_gpu_find_opp(const struct c4_gpufreq *g,
						unsigned long freq_hz)
{
	size_t i;

	for (i = 0; i < g->num_opps; i++) {
		if (g->opps[i].freq_hz >= freq_hz)
			return &g->opps[i];
	}
	return &g->opps[g->num_opps - 1];
}

static unsigned long c4_gpu_round_opp(const struct c4_gpufreq *g,
				      unsigned long freq_hz)
{
	return c4_gpu_find_opp(g, freq_hz)->freq_hz;
}

static unsigned long c4_gpu_round_down_opp(const struct c4_gpufreq *g,
					   unsigned long cap_hz)
{
	size_t i;

	for (i = g->num_opps; i > 0; i--) {
		if (g->opps[i - 1].freq_hz <= cap_hz)
			return g->opps[i - 1].freq_hz;
	}
	return g->opps[0].freq_hz;
}

static unsigned long c4_gpu_effective_max_locked(struct c4_gpufreq *g)
{
	unsigned long cap = g->max_freq_hz;
	s32 qos_khz = dev_pm_qos_read_value(g->dev, DEV_PM_QOS_MAX_FREQUENCY);

	if (qos_khz > 0 && qos_khz < S32_MAX) {
		unsigned long qos_hz = (unsigned long)qos_khz * 1000UL;

		if (qos_hz < cap)
			cap = qos_hz;
	}
	if (g->df && g->df->scaling_max_freq && g->df->scaling_max_freq < cap)
		cap = g->df->scaling_max_freq;

	return c4_gpu_round_down_opp(g, cap);
}

static int c4_gpu_set_voltage_locked(struct c4_gpufreq *g, unsigned int uv)
{
	unsigned int target_vcore = clamp_t(unsigned int, uv,
					    C4_GPU_MIN_VCORE_UV,
					    C4_GPU_MAX_VCORE_UV);
	unsigned int target_vsram;
	int cur_vcore, cur_vsram;
	bool raising;
	int ret;

	if (!g->dual_rail_ready) {
		if (target_vcore > C4_GPU_MIN_VCORE_UV)
			return -EOPNOTSUPP;
		return 0;
	}

	target_vsram = clamp_t(unsigned int,
			       max_t(unsigned int, C4_GPU_MIN_VSRAM_UV,
				     target_vcore + C4_GPU_VSRAM_DIFF_UV),
			       C4_GPU_MIN_VSRAM_UV, C4_GPU_MAX_VSRAM_UV);

	cur_vcore = g->cur_vcore_uv;
	if (cur_vcore < 0) {
		cur_vcore = regulator_get_voltage(g->vcore);
		if (cur_vcore < (int)C4_GPU_MIN_VCORE_UV)
			cur_vcore = C4_GPU_MIN_VCORE_UV;
		g->cur_vcore_uv = cur_vcore;
	}

	cur_vsram = g->cur_vsram_uv;
	if (cur_vsram < 0) {
		cur_vsram = regulator_get_voltage(g->vsram_others);
		if (cur_vsram < (int)C4_GPU_MIN_VSRAM_UV)
			cur_vsram = C4_GPU_MIN_VSRAM_UV;
		g->cur_vsram_uv = cur_vsram;
	}

	if (cur_vcore == (int)target_vcore && cur_vsram == (int)target_vsram)
		return 0;

	raising = ((int)target_vcore > cur_vcore) || ((int)target_vsram > cur_vsram);

	if ((int)target_vcore >= cur_vcore || cur_vsram < (int)target_vsram) {
		/* Voltage UP: ALWAYS raise vsram_others BEFORE vcore */
		if (cur_vsram != (int)target_vsram) {
			ret = regulator_set_voltage(g->vsram_others,
						    target_vsram,
						    C4_GPU_MAX_VSRAM_UV);
			if (ret)
				return ret;
			g->cur_vsram_uv = target_vsram;
		}
		ret = regulator_set_voltage(g->vcore, target_vcore,
					    C4_GPU_MAX_VCORE_UV);
		if (ret)
			return ret;
		g->cur_vcore_uv = target_vcore;
	} else {
		/* Voltage DOWN: ALWAYS lower vcore FIRST, never < 800 mV */
		ret = regulator_set_voltage(g->vcore, target_vcore,
					    C4_GPU_MAX_VCORE_UV);
		if (ret)
			return ret;
		g->cur_vcore_uv = target_vcore;
		if (cur_vsram != (int)target_vsram) {
			ret = regulator_set_voltage(g->vsram_others,
						    target_vsram,
						    C4_GPU_MAX_VSRAM_UV);
			if (ret)
				return ret;
			g->cur_vsram_uv = target_vsram;
		}
	}

	if (raising)
		usleep_range(30, 60);
	return 0;
}

static int c4_gpu_set_freq_locked(struct c4_gpufreq *g, unsigned long target_hz)
{
	const struct c4_gpu_opp *cur_opp, *tgt_opp;
	int ret;

	tgt_opp = c4_gpu_find_opp(g, target_hz);
	target_hz = tgt_opp->freq_hz;
	if (g->suspended)
		return 0;
	if (g->cur_freq_hz == target_hz)
		return 0;

	cur_opp = c4_gpu_find_opp(g, g->cur_freq_hz);

	/* Raise voltage BEFORE raising MFGPLL frequency */
	if (tgt_opp->volt_uv > cur_opp->volt_uv) {
		ret = c4_gpu_set_voltage_locked(g, tgt_opp->volt_uv);
		if (ret) {
			dev_warn_ratelimited(g->dev,
					     "vcore raise to %u uV failed: %d\n",
					     tgt_opp->volt_uv, ret);
			return ret;
		}
	}

	ret = c4_pvr_set_freq(target_hz);
	if (ret == -EAGAIN) {
		/* pvrsrvkm not probed yet; restore voltage and wait quietly */
		if (tgt_opp->volt_uv > cur_opp->volt_uv)
			c4_gpu_set_voltage_locked(g, cur_opp->volt_uv);
		return 0;
	}
	if (ret) {
		if (tgt_opp->volt_uv > cur_opp->volt_uv)
			c4_gpu_set_voltage_locked(g, cur_opp->volt_uv);
		dev_warn_ratelimited(g->dev, "c4_pvr_set_freq(%lu) failed: %d\n",
				     target_hz, ret);
		return ret;
	}

	g->cur_freq_hz = target_hz;

	/* Lower voltage AFTER lowering MFGPLL frequency */
	if (tgt_opp->volt_uv < cur_opp->volt_uv)
		c4_gpu_set_voltage_locked(g, tgt_opp->volt_uv);

	return 0;
}

static void c4_gpu_boost_on_work(struct work_struct *work)
{
	struct c4_gpufreq *g = container_of(work, struct c4_gpufreq, boost_on_work);
	unsigned int dur_ms = READ_ONCE(g->boost_dur_ms);
	unsigned long target;

	mutex_lock(&g->lock);
	if (!g->suspended && !g->fixed_freq_hz) {
		g->boost_active = true;
		g->boost_count++;
		target = c4_gpu_effective_max_locked(g);
		c4_gpu_set_freq_locked(g, target);
	}
	mutex_unlock(&g->lock);

	mod_delayed_work(system_wq, &g->boost_off_work, msecs_to_jiffies(dur_ms));
}

static void c4_gpu_boost_off_work(struct work_struct *work)
{
	struct c4_gpufreq *g = container_of(work, struct c4_gpufreq,
					    boost_off_work.work);

	mutex_lock(&g->lock);
	g->boost_active = false;
	mutex_unlock(&g->lock);
}

void c4_gpufreq_boost(unsigned int duration_ms);
void c4_gpufreq_boost(unsigned int duration_ms)
{
	unsigned long flags;
	struct c4_gpufreq *g;

	spin_lock_irqsave(&c4_gpu_boost_lock, flags);
	g = g_c4_gpu;
	if (g && !READ_ONCE(g->suspended)) {
		unsigned int dur = clamp_t(unsigned int, duration_ms, 50U, 2000U);

		WRITE_ONCE(g->boost_dur_ms, dur);
		queue_work(system_wq, &g->boost_on_work);
	}
	spin_unlock_irqrestore(&c4_gpu_boost_lock, flags);
}
EXPORT_SYMBOL_GPL(c4_gpufreq_boost);

static int c4_gpu_target(struct device *dev, unsigned long *freq, u32 flags)
{
	struct c4_gpufreq *g = dev_get_drvdata(dev);
	unsigned long target, cap;
	int ret;

	if (!g)
		return -ENODEV;

	mutex_lock(&g->lock);
	if (g->fixed_freq_hz) {
		target = g->fixed_freq_hz;
	} else {
		cap = c4_gpu_effective_max_locked(g);
		if (g->boost_active)
			target = cap;
		else
			target = min(c4_gpu_round_opp(g, *freq), cap);
	}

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

	if (READ_ONCE(g->fixed_freq_hz) || READ_ONCE(g->boost_active)) {
		stat->busy_time = 100;
		return 0;
	}

	ret = c4_pvr_get_stats(&busy_ns, &hw_rate, &active);
	if (ret) {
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
	unsigned long cur_hz, fixed_hz, max_hz, hw_rate = 0, busy_pct;
	u64 busy_ns = 0, boost_cnt;
	bool active = false, boost_act;
	int pvr_rc;
	int vcore_uv = g->vcore ? regulator_get_voltage(g->vcore) : -1;
	int vsram_uv = g->vsram_others ? regulator_get_voltage(g->vsram_others) : -1;

	mutex_lock(&g->lock);
	cur_hz = g->cur_freq_hz;
	fixed_hz = g->fixed_freq_hz;
	max_hz = g->max_freq_hz;
	busy_pct = g->last_busy_pct;
	boost_act = g->boost_active;
	boost_cnt = g->boost_count;
	mutex_unlock(&g->lock);

	pvr_rc = c4_pvr_get_stats(&busy_ns, &hw_rate, &active);

	seq_printf(m, "g_cur_opp_freq = %lu kHz\n", cur_hz / 1000UL);
	seq_printf(m, "g_fixed_freq = %lu kHz\n", fixed_hz / 1000UL);
	seq_printf(m, "g_max_freq = %lu kHz\n", max_hz / 1000UL);
	seq_printf(m, "g_cur_vcore = %d uV\n", vcore_uv);
	seq_printf(m, "g_cur_vsram_others = %d uV\n", vsram_uv);
	seq_printf(m, "g_dual_rail = %d\n", g->dual_rail_ready ? 1 : 0);
	seq_printf(m, "g_seg_code = 0x%x\n", g->seg_code);
	seq_printf(m, "g_pvr_ready = %d\n", pvr_rc == 0 ? 1 : 0);
	seq_printf(m, "g_hw_rate = %lu Hz\n", hw_rate);
	seq_printf(m, "g_hw_active = %d\n", active ? 1 : 0);
	seq_printf(m, "g_gpu_loading = %lu %%\n", busy_pct);
	seq_printf(m, "g_busy_ms = %llu\n", div_u64(busy_ns, 1000000ULL));
	seq_printf(m, "g_boost_active = %d\n", boost_act ? 1 : 0);
	seq_printf(m, "g_boost_count = %llu\n", boost_cnt);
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

		ret = c4_gpu_set_freq_locked(g, hz);
		if (!ret)
			g->fixed_freq_hz = hz;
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

/* /proc/gpufreq/gpufreq_max_freq (write kHz to change dynamic DVFS ceiling) */
static int max_freq_show(struct seq_file *m, void *v)
{
	struct c4_gpufreq *g = m->private;
	unsigned long max_hz;

	mutex_lock(&g->lock);
	max_hz = g->max_freq_hz;
	mutex_unlock(&g->lock);

	seq_printf(m, "%lu\n", max_hz / 1000UL);
	return 0;
}

static int max_freq_open(struct inode *inode, struct file *file)
{
	return single_open(file, max_freq_show, pde_data(inode));
}

static ssize_t max_freq_write(struct file *file, const char __user *ubuf,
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
	g->max_freq_hz = c4_gpu_round_down_opp(g, khz * 1000UL);
	if (!g->fixed_freq_hz && g->cur_freq_hz > g->max_freq_hz)
		c4_gpu_set_freq_locked(g, g->max_freq_hz);
	mutex_unlock(&g->lock);

	return len;
}

static const struct proc_ops max_freq_ops = {
	.proc_open	= max_freq_open,
	.proc_read	= seq_read,
	.proc_write	= max_freq_write,
	.proc_lseek	= seq_lseek,
	.proc_release	= single_release,
};

static u32 c4_gpu_read_segment(struct device *dev)
{
	struct nvmem_cell *cell;
	void *buf;
	size_t len = 0;
	u32 seg = 0x09;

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
	unsigned long flags;
	size_t i;
	int ret;

	if (!of_machine_is_compatible("keenplus,c4"))
		return -ENODEV;

	g = devm_kzalloc(dev, sizeof(*g), GFP_KERNEL);
	if (!g)
		return -ENOMEM;

	g->dev = dev;
	g->cur_vcore_uv = -1;
	g->cur_vsram_uv = -1;
	mutex_init(&g->lock);
	INIT_WORK(&g->boost_on_work, c4_gpu_boost_on_work);
	INIT_DELAYED_WORK(&g->boost_off_work, c4_gpu_boost_off_work);
	platform_set_drvdata(pdev, g);

	g->vcore = devm_regulator_get_optional(dev, "vcore");
	if (IS_ERR(g->vcore))
		g->vcore = NULL;

	g->vsram_others = devm_regulator_get_optional(dev, "vsram-others");
	if (IS_ERR(g->vsram_others))
		g->vsram_others = NULL;

	g->seg_code = c4_gpu_read_segment(dev);
	if (g->seg_code == 0x01 || g->seg_code == 0x02 ||
	    g->seg_code == 0x06 || g->seg_code == 0x07) {
		g->opps = c4_mt6765_oc_opps;
		g->num_opps = ARRAY_SIZE(c4_mt6765_oc_opps);
	} else {
		g->opps = c4_mt6762_oc_opps;
		g->num_opps = ARRAY_SIZE(c4_mt6762_oc_opps);
	}

	if (g->vcore) {
		int uv = regulator_get_voltage(g->vcore);

		g->cur_vcore_uv = uv;
		if (uv > 0 && uv < (int)C4_GPU_MIN_VCORE_UV) {
			dev_warn(dev, "vcore=%d uV < %u uV, clamping GPU to 400 MHz\n",
				 uv, C4_GPU_MIN_VCORE_UV);
			g->num_opps = 1;
		}
	}

	if (g->vcore && g->vsram_others && g->num_opps > 1) {
		g->cur_vsram_uv = regulator_get_voltage(g->vsram_others);
		g->dual_rail_ready = true;
	} else if (g->num_opps > 1) {
		/* Without vsram-others rail, cap strictly to 800 mV OPPs (<= 680 MHz) */
		size_t safe_cnt = 1;

		for (i = 0; i < g->num_opps; i++) {
			if (g->opps[i].volt_uv <= C4_GPU_MIN_VCORE_UV)
				safe_cnt = i + 1;
		}
		g->num_opps = safe_cnt;
	}

	g->cur_freq_hz = g->opps[0].freq_hz; /* Matches PVR initial 400 MHz OPP */
	g->max_freq_hz = c4_gpu_round_down_opp(g, (unsigned long)gpu_max_khz * 1000UL);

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
	g->profile.polling_ms = 16;
	g->profile.target = c4_gpu_target;
	g->profile.get_dev_status = c4_gpu_get_dev_status;
	g->profile.get_cur_freq = c4_gpu_get_cur_freq;

	g->ondemand_data.upthreshold = 20;
	g->ondemand_data.downdifferential = 8;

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

	spin_lock_irqsave(&c4_gpu_boost_lock, flags);
	g_c4_gpu = g;
	spin_unlock_irqrestore(&c4_gpu_boost_lock, flags);

	g->proc_dir = proc_mkdir("gpufreq", NULL);
	if (g->proc_dir) {
		proc_create_data("gpufreq_opp_dump", 0444, g->proc_dir,
				 &opp_dump_ops, g);
		proc_create_data("gpufreq_var_dump", 0444, g->proc_dir,
				 &var_dump_ops, g);
		proc_create_data("gpufreq_opp_freq", 0664, g->proc_dir,
				 &opp_freq_ops, g);
		proc_create_data("gpufreq_max_freq", 0664, g->proc_dir,
				 &max_freq_ops, g);
	}

	dev_info(dev,
		 "C4 GPUFreq OC ready: seg=0x%x table=[%lu..%lu MHz] cap=%lu MHz (%zu OPPs, dual_rail=%d, poll=16ms, up=20%%)\n",
		 g->seg_code,
		 g->opps[0].freq_hz / 1000000UL,
		 g->opps[g->num_opps - 1].freq_hz / 1000000UL,
		 g->max_freq_hz / 1000000UL,
		 g->num_opps, g->dual_rail_ready ? 1 : 0);
	return 0;
}

static void c4_gpufreq_remove(struct platform_device *pdev)
{
	struct c4_gpufreq *g = platform_get_drvdata(pdev);
	unsigned long flags;

	if (!g)
		return;

	spin_lock_irqsave(&c4_gpu_boost_lock, flags);
	if (g_c4_gpu == g)
		g_c4_gpu = NULL;
	spin_unlock_irqrestore(&c4_gpu_boost_lock, flags);

	cancel_work_sync(&g->boost_on_work);
	cancel_delayed_work_sync(&g->boost_off_work);

	if (g->proc_dir)
		proc_remove(g->proc_dir);
	if (g->cdev)
		devfreq_cooling_unregister(g->cdev);

	mutex_lock(&g->lock);
	if (g->cur_freq_hz > g->opps[0].freq_hz)
		c4_gpu_set_freq_locked(g, g->opps[0].freq_hz);
	mutex_unlock(&g->lock);

	dev_pm_opp_remove_all_dynamic(g->dev);
}

static int c4_gpufreq_suspend(struct device *dev)
{
	struct c4_gpufreq *g = dev_get_drvdata(dev);

	WRITE_ONCE(g->suspended, true);
	cancel_work_sync(&g->boost_on_work);
	cancel_delayed_work_sync(&g->boost_off_work);

	mutex_lock(&g->lock);
	g->boost_active = false;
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

MODULE_DESCRIPTION("KeenPlus C4 MT6762/MT6765 Cooperative GPU DVFS, OC & Cooling Driver");
MODULE_LICENSE("GPL");
