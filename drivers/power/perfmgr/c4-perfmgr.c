// SPDX-License-Identifier: GPL-2.0-only
/*
 * KeenPlus C4 (MT6762 / MT6765) MTK PowerHAL / PerfMgr / PPM & Input Boost Bridge.
 *
 * Exposes /proc/perfmgr, /proc/ppm, and /proc/cpufreq interfaces expected by
 * vendor.mediatek.hardware.mtkpower@1.0-service (libpowerhal.so) and
 * libperfctl_vendor.so, translating touch boost, launch/scroll hints, and
 * cluster frequency floors to standard GKI freq_qos and cpu_latency_qos.
 *
 * Also registers a passive Linux input_handler on the touchscreen and keys so
 * pure AOSP Android 17 GSIs get zero-lag in-kernel CPU + CCI + GPU boost on
 * every touch, swipe, and button press without waiting for proprietary hints.
 */
#include <linux/atomic.h>
#include <linux/cpufreq.h>
#include <linux/input.h>
#include <linux/ioctl.h>
#include <linux/jiffies.h>
#include <linux/ktime.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/pm_qos.h>
#include <linux/proc_fs.h>
#include <linux/seq_file.h>
#include <linux/slab.h>
#include <linux/spinlock.h>
#include <linux/uaccess.h>
#include <linux/wait.h>
#include <linux/workqueue.h>

extern void c4_gpufreq_boost(unsigned int duration_ms);

/* Descending frequency tables matching C4 c4-cpufreq official OPP15 bins (kHz) */
static const unsigned int c4_cl0_freqs[] = {
	2201000, 2139000, 2074000, 2009000, 1944000, 1879000, 1814000,
	1617000, 1484000, 1351000, 1218000, 1085000, 979000, 900000
};

static const unsigned int c4_cl1_freqs[] = {
	1700000, 1682000, 1579000, 1491000, 1402000, 1314000, 1226000,
	1138000, 948000, 846000, 745000, 643000, 542000, 501000, 400000
};

/* /proc/perfmgr/perf_ioctl commands matching libperfctl_vendor.so */
struct c4_fpsgo_pkg {
	__s32 pid;
	__s32 hint;
	__s64 value1;
	__s64 value2;
	__s64 value3;
	__s64 value4;
};
static_assert(sizeof(struct c4_fpsgo_pkg) == 40);

struct c4_eas_pkg {
	__s32 tid;
	__s32 prefer;
};
static_assert(sizeof(struct c4_eas_pkg) == 8);

#define PERFMGR_IOC_QUEUE		_IOW('g', 1, struct c4_fpsgo_pkg)
#define PERFMGR_IOC_DEQUEUE		_IOW('g', 3, struct c4_fpsgo_pkg)
#define PERFMGR_IOC_VSYNC		_IOW('g', 5, struct c4_fpsgo_pkg)
#define PERFMGR_IOC_TOUCH		_IOW('g', 10, struct c4_fpsgo_pkg)
#define PERFMGR_IOC_SWAP		_IOW('g', 14, struct c4_fpsgo_pkg)
#define PERFMGR_IOC_CONNECT		_IOW('g', 15, struct c4_fpsgo_pkg)
#define PERFMGR_IOC_BQID		_IOW('g', 16, struct c4_fpsgo_pkg)
#define PERFMGR_IOC_GET_FPS		_IOW('g', 17, struct c4_fpsgo_pkg)
#define PERFMGR_IOC_GET_CMD		_IOW('g', 18, struct c4_fpsgo_pkg)
#define PERFMGR_IOC_GBE_CMD		_IOW('g', 19, struct c4_fpsgo_pkg)
#define PERFMGR_IOC_GET_FSTB_ACTIVE	_IOW('g', 20, struct c4_fpsgo_pkg)
#define PERFMGR_IOC_WAIT_FSTB_ACTIVE	_IOW('g', 21, struct c4_fpsgo_pkg)
#define PERFMGR_IOC_SBE_RESCUE		_IOW('g', 22, struct c4_fpsgo_pkg)
#define PERFMGR_EAS_CPU_PREFER		_IOW('g', 1, struct c4_eas_pkg)

struct c4_perf_state {
	struct mutex lock;
	spinlock_t ioctl_lock;

	bool qos_ready[2];
	struct freq_qos_request qos_min[2];
	struct freq_qos_request qos_max[2];
	struct pm_qos_request lat_req;
	bool lat_ready;

	/* Requested bounds (kHz, -1 = unconstrained) */
	int perf_min[2];
	int perf_max[2];
	int ppm_min[2];
	int ppm_max[2];

	/* Touch boost config & state */
	int touch_enable;
	int touch_opp;
	u64 touch_duration_ns;
	int touch_active_us;
	int touch_uclamp;
	bool touch_active;
	unsigned long last_input_jiffies;
	atomic64_t input_boost_cnt;
	bool input_registered;
	struct work_struct touch_on_work;
	struct delayed_work touch_off_work;

	/* EAS / PowerHAL mirror parameters */
	int sched_boost;
	int ta_uclamp_min;
	int fg_uclamp_min;
	int bg_uclamp_min;
	int root_uclamp_min;
	int prefer_idle;
	int cpu_prefer;
	int cfp_up;
	int cfp_down;
	int dram_opp;
	int power_mode;

	/* Frame rate tracking for xgfGetFPS */
	ktime_t last_swap_ns;
	unsigned int measured_fps;
	wait_queue_head_t fps_wq;
	bool exiting;
};

static struct c4_perf_state g_perf;

static struct proc_dir_entry *p_perfmgr;
static struct proc_dir_entry *p_boost_ctrl;
static struct proc_dir_entry *p_topo_ctrl;
static struct proc_dir_entry *p_cpu_ctrl;
static struct proc_dir_entry *p_eas_ctrl;
static struct proc_dir_entry *p_dram_ctrl;
static struct proc_dir_entry *p_tchbst;
static struct proc_dir_entry *p_tchbst_user;
static struct proc_dir_entry *p_legacy;
static struct proc_dir_entry *p_smart;
static struct proc_dir_entry *p_ppm;
static struct proc_dir_entry *p_ppm_policy;
static struct proc_dir_entry *p_cpufreq_dir;

static unsigned int resolve_freq_val(int cl, int val, bool is_max)
{
	const unsigned int *tbl = cl ? c4_cl1_freqs : c4_cl0_freqs;
	size_t n = cl ? ARRAY_SIZE(c4_cl1_freqs) : ARRAY_SIZE(c4_cl0_freqs);
	unsigned int min_khz = tbl[n - 1];
	unsigned int max_khz = tbl[0];

	if (val < 0)
		return is_max ? max_khz : min_khz;
	if (val < (int)n)
		return tbl[val];
	if (val < 100)
		return min_khz;
	return clamp_t(unsigned int, (unsigned int)val, min_khz, max_khz);
}

static void ensure_qos_init_locked(void)
{
	int cl;

	for (cl = 0; cl < 2; cl++) {
		struct cpufreq_policy *pol;
		int cpu = cl ? 4 : 0;

		if (g_perf.qos_ready[cl] || cpu >= nr_cpu_ids || !cpu_online(cpu))
			continue;
		pol = cpufreq_cpu_get(cpu);
		if (!pol)
			continue;
		if (freq_qos_add_request(&pol->constraints, &g_perf.qos_min[cl],
					 FREQ_QOS_MIN, FREQ_QOS_MIN_DEFAULT_VALUE) >= 0) {
			if (freq_qos_add_request(&pol->constraints, &g_perf.qos_max[cl],
						 FREQ_QOS_MAX, FREQ_QOS_MAX_DEFAULT_VALUE) >= 0) {
				g_perf.qos_ready[cl] = true;
			} else {
				freq_qos_remove_request(&g_perf.qos_min[cl]);
			}
		}
		cpufreq_cpu_put(pol);
	}
	if (!g_perf.lat_ready) {
		cpu_latency_qos_add_request(&g_perf.lat_req,
					    PM_QOS_CPU_LATENCY_DEFAULT_VALUE);
		g_perf.lat_ready = true;
	}
}

static void apply_limits_locked(void)
{
	int cl;
	bool want_low_lat = false;

	ensure_qos_init_locked();

	for (cl = 0; cl < 2; cl++) {
		const unsigned int *tbl = cl ? c4_cl1_freqs : c4_cl0_freqs;
		size_t n = cl ? ARRAY_SIZE(c4_cl1_freqs) : ARRAY_SIZE(c4_cl0_freqs);
		unsigned int min_f = tbl[n - 1];
		unsigned int max_f = tbl[0];

		if (g_perf.perf_min[cl] >= 0)
			min_f = max(min_f, resolve_freq_val(cl, g_perf.perf_min[cl], false));
		if (g_perf.ppm_min[cl] >= 0)
			min_f = max(min_f, resolve_freq_val(cl, g_perf.ppm_min[cl], false));

		if (g_perf.perf_max[cl] >= 0)
			max_f = min(max_f, resolve_freq_val(cl, g_perf.perf_max[cl], true));
		if (g_perf.ppm_max[cl] >= 0)
			max_f = min(max_f, resolve_freq_val(cl, g_perf.ppm_max[cl], true));

		/* Touch boost floor */
		if (g_perf.touch_active && g_perf.touch_enable) {
			unsigned int opp = clamp_t(unsigned int, g_perf.touch_opp, 0, n - 1);

			min_f = max(min_f, tbl[opp]);
			want_low_lat = true;
		}

		/* EAS / sched_boost hints boost responsiveness on active UI */
		if (g_perf.ta_uclamp_min >= 80 || g_perf.sched_boost > 0) {
			min_f = max(min_f, tbl[min_t(size_t, 2, n - 1)]);
			want_low_lat = true;
		} else if (g_perf.ta_uclamp_min > 0) {
			min_f = max(min_f, tbl[min_t(size_t, 4, n - 1)]);
		}

		if (g_perf.perf_min[cl] >= (int)tbl[n - 1])
			want_low_lat = true;

		if (min_f > max_f)
			min_f = max_f;

		if (g_perf.qos_ready[cl]) {
			freq_qos_update_request(&g_perf.qos_min[cl], min_f);
			freq_qos_update_request(&g_perf.qos_max[cl], max_f);
		}
	}

	if (g_perf.lat_ready) {
		s32 lat = want_low_lat ? 80 : PM_QOS_CPU_LATENCY_DEFAULT_VALUE;

		cpu_latency_qos_update_request(&g_perf.lat_req, lat);
	}
}

static void touch_on_work_fn(struct work_struct *work)
{
	unsigned long jif;
	unsigned int gpu_ms;
	bool enabled;

	mutex_lock(&g_perf.lock);
	enabled = g_perf.touch_enable != 0;
	if (enabled) {
		u64 dur_ns = clamp_t(u64, g_perf.touch_duration_ns,
				     300000000ULL, 1500000000ULL);

		g_perf.touch_active = true;
		apply_limits_locked();
		jif = nsecs_to_jiffies(dur_ns);
		gpu_ms = (unsigned int)div64_u64(dur_ns, 1000000ULL) + 50U;
	} else {
		jif = 0;
		gpu_ms = 0;
	}
	mutex_unlock(&g_perf.lock);

	if (enabled) {
		c4_gpufreq_boost(gpu_ms);
		mod_delayed_work(system_wq, &g_perf.touch_off_work, jif);
	}
}

static void touch_off_work_fn(struct work_struct *work)
{
	mutex_lock(&g_perf.lock);
	g_perf.touch_active = false;
	apply_limits_locked();
	mutex_unlock(&g_perf.lock);
}

static void trigger_touch_boost(bool on)
{
	if (READ_ONCE(g_perf.exiting))
		return;
	if (on)
		queue_work(system_wq, &g_perf.touch_on_work);
	else
		mod_delayed_work(system_wq, &g_perf.touch_off_work,
				 msecs_to_jiffies(30));
}

/* Passive in-kernel Linux input_handler for zero-lag AOSP touch/key boost */
static void c4_perf_input_event(struct input_handle *handle,
				unsigned int type, unsigned int code, int value)
{
	unsigned long now, last;

	if (!READ_ONCE(g_perf.touch_enable) || READ_ONCE(g_perf.exiting))
		return;

	if (type == EV_ABS) {
		if (code != ABS_MT_POSITION_X && code != ABS_MT_POSITION_Y &&
		    code != ABS_MT_TRACKING_ID)
			return;
	} else if (type == EV_KEY) {
		if (value != 1)
			return;
		if (code != BTN_TOUCH && code != KEY_POWER &&
		    code != KEY_VOLUMEUP && code != KEY_VOLUMEDOWN &&
		    code != KEY_HOME && code != KEY_BACK)
			return;
	} else {
		return;
	}

	now = jiffies;
	last = READ_ONCE(g_perf.last_input_jiffies);
	if (time_after_eq(now, last + msecs_to_jiffies(50))) {
		WRITE_ONCE(g_perf.last_input_jiffies, now);
		atomic64_inc(&g_perf.input_boost_cnt);
		queue_work(system_wq, &g_perf.touch_on_work);
	}
}

static bool c4_perf_input_match(struct input_handler *handler,
				struct input_dev *dev)
{
	if (test_bit(EV_ABS, dev->evbit) &&
	    (test_bit(ABS_MT_POSITION_X, dev->absbit) ||
	     test_bit(ABS_MT_TRACKING_ID, dev->absbit)))
		return true;
	if (test_bit(EV_KEY, dev->evbit) &&
	    (test_bit(KEY_POWER, dev->keybit) ||
	     test_bit(KEY_VOLUMEUP, dev->keybit) ||
	     test_bit(KEY_VOLUMEDOWN, dev->keybit) ||
	     test_bit(KEY_HOME, dev->keybit)))
		return true;
	return false;
}

static int c4_perf_input_connect(struct input_handler *handler,
				 struct input_dev *dev,
				 const struct input_device_id *id)
{
	struct input_handle *handle;
	int err;

	handle = kzalloc(sizeof(*handle), GFP_KERNEL);
	if (!handle)
		return -ENOMEM;

	handle->dev = dev;
	handle->handler = handler;
	handle->name = "c4-perfmgr-boost";

	err = input_register_handle(handle);
	if (err)
		goto err_free;

	err = input_open_device(handle);
	if (err)
		goto err_unreg;

	return 0;

err_unreg:
	input_unregister_handle(handle);
err_free:
	kfree(handle);
	return err;
}

static void c4_perf_input_disconnect(struct input_handle *handle)
{
	input_close_device(handle);
	input_unregister_handle(handle);
	kfree(handle);
}

static const struct input_device_id c4_perf_input_ids[] = {
	{
		.flags = INPUT_DEVICE_ID_MATCH_EVBIT,
		.evbit = { BIT_MASK(EV_ABS) },
	},
	{
		.flags = INPUT_DEVICE_ID_MATCH_EVBIT,
		.evbit = { BIT_MASK(EV_KEY) },
	},
	{ },
};

static struct input_handler c4_perf_input_handler = {
	.name			= "c4-perfmgr-boost",
	.passive_observer	= true,
	.event			= c4_perf_input_event,
	.match			= c4_perf_input_match,
	.connect		= c4_perf_input_connect,
	.disconnect		= c4_perf_input_disconnect,
	.id_table		= c4_perf_input_ids,
};

static int read_kbuf(const char __user *ubuf, size_t len, char *kbuf, size_t ksz)
{
	size_t n;

	if (!len || len >= ksz)
		return -EINVAL;
	n = min(len, ksz - 1);
	if (copy_from_user(kbuf, ubuf, n))
		return -EFAULT;
	kbuf[n] = '\0';
	return 0;
}

/* Simple integer sysfs/procfs helpers */
struct c4_int_attr {
	const char *name;
	struct proc_dir_entry *parent;
	int *ptr;
	int min_v;
	int max_v;
	bool trigger_apply;
};

static int int_proc_show(struct seq_file *m, void *v)
{
	struct c4_int_attr *a = m->private;
	int val;

	mutex_lock(&g_perf.lock);
	val = *a->ptr;
	mutex_unlock(&g_perf.lock);
	seq_printf(m, "%d\n", val);
	return 0;
}

static int int_proc_open(struct inode *inode, struct file *file)
{
	return single_open(file, int_proc_show, pde_data(inode));
}

static ssize_t int_proc_write(struct file *file, const char __user *ubuf,
			      size_t len, loff_t *ppos)
{
	struct c4_int_attr *a = pde_data(file_inode(file));
	char kbuf[64];
	int val, ret;

	ret = read_kbuf(ubuf, len, kbuf, sizeof(kbuf));
	if (ret)
		return ret;
	if (kstrtoint(strim(kbuf), 0, &val)) {
		/* Ignore prefixed forms like "1^val" by parsing last token */
		char *p = strchr(kbuf, '^');

		if (!p || kstrtoint(strim(p + 1), 0, &val))
			return -EINVAL;
	}
	val = clamp(val, a->min_v, a->max_v);
	mutex_lock(&g_perf.lock);
	*a->ptr = val;
	if (a->trigger_apply)
		apply_limits_locked();
	mutex_unlock(&g_perf.lock);
	return len;
}

static const struct proc_ops int_proc_ops = {
	.proc_open	= int_proc_open,
	.proc_read	= seq_read,
	.proc_write	= int_proc_write,
	.proc_lseek	= seq_lseek,
	.proc_release	= single_release,
};

/* Static read-only string nodes */
static int ro_str_show(struct seq_file *m, void *v)
{
	seq_printf(m, "%s", (const char *)m->private);
	return 0;
}

static int ro_str_open(struct inode *inode, struct file *file)
{
	return single_open(file, ro_str_show, pde_data(inode));
}

static const struct proc_ops ro_str_ops = {
	.proc_open	= ro_str_open,
	.proc_read	= seq_read,
	.proc_lseek	= seq_lseek,
	.proc_release	= single_release,
};

/* /proc/ppm/dump_cluster_{0,1}_dvfs_table */
static int dvfs_table_show(struct seq_file *m, void *v)
{
	int cl = (unsigned long)m->private ? 1 : 0;
	const unsigned int *tbl = cl ? c4_cl1_freqs : c4_cl0_freqs;
	size_t n = cl ? ARRAY_SIZE(c4_cl1_freqs) : ARRAY_SIZE(c4_cl0_freqs);
	size_t i;

	for (i = 0; i < n; i++)
		seq_printf(m, "%u%c", tbl[i], (i + 1 == n) ? '\n' : ' ');
	return 0;
}

static int dvfs_table_open(struct inode *inode, struct file *file)
{
	return single_open(file, dvfs_table_show, pde_data(inode));
}

static const struct proc_ops dvfs_table_ops = {
	.proc_open	= dvfs_table_open,
	.proc_read	= seq_read,
	.proc_lseek	= seq_lseek,
	.proc_release	= single_release,
};

/* perfserv_freq & userlimit_cpu_freq parsers */
static int parse_ints(const char *s, int *out, int max_cnt)
{
	int cnt = 0;
	const char *p = s;

	while (*p && cnt < max_cnt) {
		char *end;
		long v;

		while (*p && (*p == ' ' || *p == '\t' || *p == '\n' || *p == '\r' || *p == ','))
			p++;
		if (!*p)
			break;
		v = simple_strtol(p, &end, 0);
		if (end == p)
			break;
		out[cnt++] = (int)v;
		p = end;
	}
	return cnt;
}

static int perfserv_freq_show(struct seq_file *m, void *v)
{
	mutex_lock(&g_perf.lock);
	seq_printf(m, "cluster0: min=%d max=%d, cluster1: min=%d max=%d\n",
		   g_perf.perf_min[0], g_perf.perf_max[0],
		   g_perf.perf_min[1], g_perf.perf_max[1]);
	mutex_unlock(&g_perf.lock);
	return 0;
}

static int perfserv_freq_open(struct inode *inode, struct file *file)
{
	return single_open(file, perfserv_freq_show, pde_data(inode));
}

static ssize_t perfserv_freq_write(struct file *file, const char __user *ubuf,
				   size_t len, loff_t *ppos)
{
	char kbuf[128];
	int vals[4];
	int n, ret;

	ret = read_kbuf(ubuf, len, kbuf, sizeof(kbuf));
	if (ret)
		return ret;
	n = parse_ints(kbuf, vals, 4);
	if (n < 2)
		return -EINVAL;

	mutex_lock(&g_perf.lock);
	if (n >= 4) {
		g_perf.perf_min[0] = vals[0];
		g_perf.perf_max[0] = vals[1];
		g_perf.perf_min[1] = vals[2];
		g_perf.perf_max[1] = vals[3];
	} else if (n == 3) {
		int cl = clamp(vals[0], 0, 1);

		g_perf.perf_min[cl] = vals[1];
		g_perf.perf_max[cl] = vals[2];
	} else {
		g_perf.perf_min[0] = vals[0];
		g_perf.perf_min[1] = vals[1];
	}
	apply_limits_locked();
	mutex_unlock(&g_perf.lock);
	return len;
}

static const struct proc_ops perfserv_freq_ops = {
	.proc_open	= perfserv_freq_open,
	.proc_read	= seq_read,
	.proc_write	= perfserv_freq_write,
	.proc_lseek	= seq_lseek,
	.proc_release	= single_release,
};

static int ppm_freq_show(struct seq_file *m, void *v)
{
	mutex_lock(&g_perf.lock);
	seq_printf(m, "0 %d %d\n1 %d %d\n",
		   g_perf.ppm_min[0], g_perf.ppm_max[0],
		   g_perf.ppm_min[1], g_perf.ppm_max[1]);
	mutex_unlock(&g_perf.lock);
	return 0;
}

static int ppm_freq_open(struct inode *inode, struct file *file)
{
	return single_open(file, ppm_freq_show, pde_data(inode));
}

static ssize_t ppm_freq_write(struct file *file, const char __user *ubuf,
			      size_t len, loff_t *ppos)
{
	char kbuf[128];
	int vals[4];
	int n, ret;

	ret = read_kbuf(ubuf, len, kbuf, sizeof(kbuf));
	if (ret)
		return ret;
	n = parse_ints(kbuf, vals, 4);
	if (n < 2)
		return -EINVAL;

	mutex_lock(&g_perf.lock);
	if (n >= 4) {
		g_perf.ppm_min[0] = vals[0];
		g_perf.ppm_max[0] = vals[1];
		g_perf.ppm_min[1] = vals[2];
		g_perf.ppm_max[1] = vals[3];
	} else if (n == 3) {
		int cl = clamp(vals[0], 0, 1);

		g_perf.ppm_min[cl] = vals[1];
		g_perf.ppm_max[cl] = vals[2];
	} else {
		int cl = clamp(vals[0], 0, 1);

		g_perf.ppm_min[cl] = vals[1];
	}
	apply_limits_locked();
	mutex_unlock(&g_perf.lock);
	return len;
}

static const struct proc_ops ppm_freq_ops = {
	.proc_open	= ppm_freq_open,
	.proc_read	= seq_read,
	.proc_write	= ppm_freq_write,
	.proc_lseek	= seq_lseek,
	.proc_release	= single_release,
};

/* /proc/perfmgr/tchbst/user/usrtch */
static int usrtch_show(struct seq_file *m, void *v)
{
	mutex_lock(&g_perf.lock);
	seq_printf(m, "enable=%d touch_opp=%d duration=%llu active_time=%d uclamp=%d active=%d input_boosts=%lld\n",
		   g_perf.touch_enable, g_perf.touch_opp, g_perf.touch_duration_ns,
		   g_perf.touch_active_us, g_perf.touch_uclamp, g_perf.touch_active,
		   (long long)atomic64_read(&g_perf.input_boost_cnt));
	mutex_unlock(&g_perf.lock);
	return 0;
}

static int usrtch_open(struct inode *inode, struct file *file)
{
	return single_open(file, usrtch_show, pde_data(inode));
}

static ssize_t usrtch_write(struct file *file, const char __user *ubuf,
			    size_t len, loff_t *ppos)
{
	char kbuf[128];
	char *caret;
	int val, ret;
	u64 val64;

	ret = read_kbuf(ubuf, len, kbuf, sizeof(kbuf));
	if (ret)
		return ret;
	strim(kbuf);
	caret = strchr(kbuf, '^');
	if (!caret)
		caret = strchr(kbuf, ' ');

	mutex_lock(&g_perf.lock);
	if (caret) {
		*caret++ = '\0';
		if (!strcmp(kbuf, "touch_opp") && !kstrtoint(strim(caret), 0, &val)) {
			g_perf.touch_opp = clamp(val, 0, 5);
		} else if (!strcmp(kbuf, "duration") && !kstrtou64(strim(caret), 0, &val64)) {
			/* Keep >= 300 ms floor so legacy mtkpower 100 ms writes don't starve A17 blur */
			g_perf.touch_duration_ns = clamp_t(u64, val64, 300000000ULL, 2000000000ULL);
		} else if (!strcmp(kbuf, "active_time") && !kstrtoint(strim(caret), 0, &val)) {
			g_perf.touch_active_us = clamp(val, 0, 1000000);
		} else if (!strcmp(kbuf, "enable") && !kstrtoint(strim(caret), 0, &val)) {
			g_perf.touch_enable = val ? 1 : 0;
		} else if (!strcmp(kbuf, "uclamp") && !kstrtoint(strim(caret), 0, &val)) {
			g_perf.touch_uclamp = clamp(val, 0, 100);
		}
	} else if (!kstrtoint(kbuf, 0, &val)) {
		mutex_unlock(&g_perf.lock);
		trigger_touch_boost(val != 0);
		return len;
	}
	mutex_unlock(&g_perf.lock);
	return len;
}

static const struct proc_ops usrtch_ops = {
	.proc_open	= usrtch_open,
	.proc_read	= seq_read,
	.proc_write	= usrtch_write,
	.proc_lseek	= seq_lseek,
	.proc_release	= single_release,
};

/* /proc/perfmgr/perf_ioctl, perfmgr_ioctl, eas_ioctl */
static long perf_ioctl_dispatch(struct file *file, unsigned int cmd, unsigned long arg)
{
	struct c4_fpsgo_pkg pkg;
	struct c4_eas_pkg eas;
	unsigned long flags;
	ktime_t now;
	s64 delta_ns;

	switch (cmd) {
	case PERFMGR_IOC_TOUCH:
		if (copy_from_user(&pkg, (void __user *)arg, sizeof(pkg)))
			return -EFAULT;
		trigger_touch_boost(pkg.value1 != 0);
		return 0;
	case PERFMGR_IOC_SWAP:
	case PERFMGR_IOC_QUEUE:
		if (copy_from_user(&pkg, (void __user *)arg, sizeof(pkg)))
			return -EFAULT;
		if (cmd == PERFMGR_IOC_SWAP) {
			now = ktime_get();
			spin_lock_irqsave(&g_perf.ioctl_lock, flags);
			if (ktime_to_ns(g_perf.last_swap_ns)) {
				delta_ns = ktime_to_ns(ktime_sub(now, g_perf.last_swap_ns));
				if (delta_ns > 1000000LL && delta_ns < 1000000000LL)
					g_perf.measured_fps = (unsigned int)div64_s64(1000000000LL, delta_ns);
			}
			g_perf.last_swap_ns = now;
			spin_unlock_irqrestore(&g_perf.ioctl_lock, flags);
		}
		return 0;
	case PERFMGR_IOC_DEQUEUE:
	case PERFMGR_IOC_VSYNC:
	case PERFMGR_IOC_CONNECT:
	case PERFMGR_IOC_BQID:
	case PERFMGR_IOC_SBE_RESCUE:
		return 0;
	case PERFMGR_IOC_WAIT_FSTB_ACTIVE:
		if (copy_from_user(&pkg, (void __user *)arg, sizeof(pkg)))
			return -EFAULT;
		if (wait_event_interruptible_timeout(g_perf.fps_wq,
						     READ_ONCE(g_perf.exiting),
						     msecs_to_jiffies(1000)) < 0 ||
		    READ_ONCE(g_perf.exiting))
			return -ERESTARTSYS;
		pkg.pid = 0;
		if (copy_to_user((void __user *)arg, &pkg, sizeof(pkg)))
			return -EFAULT;
		return 0;
	case PERFMGR_IOC_GET_FPS:
		if (copy_from_user(&pkg, (void __user *)arg, sizeof(pkg)))
			return -EFAULT;
		if (wait_event_interruptible_timeout(g_perf.fps_wq,
						     READ_ONCE(g_perf.exiting),
						     msecs_to_jiffies(1000)) < 0 ||
		    READ_ONCE(g_perf.exiting))
			return -ERESTARTSYS;
		spin_lock_irqsave(&g_perf.ioctl_lock, flags);
		pkg.hint = g_perf.measured_fps ? (s32)g_perf.measured_fps : 56;
		spin_unlock_irqrestore(&g_perf.ioctl_lock, flags);
		if (copy_to_user((void __user *)arg, &pkg, sizeof(pkg)))
			return -EFAULT;
		return 0;
	case PERFMGR_IOC_GET_CMD:
	case PERFMGR_IOC_GBE_CMD:
	case PERFMGR_IOC_GET_FSTB_ACTIVE:
		return 0;
	case PERFMGR_EAS_CPU_PREFER:
		if (copy_from_user(&eas, (void __user *)arg, sizeof(eas)))
			return -EFAULT;
		return 0;
	default:
		return -ENOTTY;
	}
}

static int perf_ioctl_show(struct seq_file *m, void *v)
{
	seq_printf(m, "c4-perfmgr fps=%u touch_active=%d input_boosts=%lld\n",
		   g_perf.measured_fps, g_perf.touch_active,
		   (long long)atomic64_read(&g_perf.input_boost_cnt));
	return 0;
}

static int perf_ioctl_open(struct inode *inode, struct file *file)
{
	return single_open(file, perf_ioctl_show, NULL);
}

static const struct proc_ops perf_ioctl_ops = {
	.proc_open	= perf_ioctl_open,
	.proc_read	= seq_read,
	.proc_lseek	= seq_lseek,
	.proc_release	= single_release,
	.proc_ioctl	= perf_ioctl_dispatch,
#ifdef CONFIG_COMPAT
	.proc_compat_ioctl = perf_ioctl_dispatch,
#endif
};

static int noop_show(struct seq_file *m, void *v)
{
	seq_puts(m, "0\n");
	return 0;
}

static int noop_open(struct inode *inode, struct file *file)
{
	return single_open(file, noop_show, NULL);
}

static ssize_t noop_write(struct file *file, const char __user *ubuf,
			  size_t len, loff_t *ppos)
{
	return len;
}

static const struct proc_ops noop_ops = {
	.proc_open	= noop_open,
	.proc_read	= seq_read,
	.proc_write	= noop_write,
	.proc_lseek	= seq_lseek,
	.proc_release	= single_release,
};

static struct c4_int_attr int_attrs[16];
static int int_attr_cnt;

static void add_int_node(struct proc_dir_entry *parent, const char *name,
			 umode_t mode, int *ptr, int min_v, int max_v, bool apply)
{
	struct c4_int_attr *a;

	if (WARN_ON(int_attr_cnt >= ARRAY_SIZE(int_attrs)))
		return;
	a = &int_attrs[int_attr_cnt++];
	a->name = name;
	a->parent = parent;
	a->ptr = ptr;
	a->min_v = min_v;
	a->max_v = max_v;
	a->trigger_apply = apply;
	proc_create_data(name, mode, parent, &int_proc_ops, a);
}

static int __init c4_perfmgr_init(void)
{
	int cl, ret;

	mutex_init(&g_perf.lock);
	spin_lock_init(&g_perf.ioctl_lock);
	init_waitqueue_head(&g_perf.fps_wq);
	g_perf.exiting = false;
	for (cl = 0; cl < 2; cl++) {
		g_perf.perf_min[cl] = -1;
		g_perf.perf_max[cl] = -1;
		g_perf.ppm_min[cl] = -1;
		g_perf.ppm_max[cl] = -1;
	}
	g_perf.touch_enable = 1;
	g_perf.touch_opp = 1; /* Cl0 2139 MHz, Cl1 1682 MHz floor on touch (max 2201/1700) */
	g_perf.touch_duration_ns = 400000000ULL;
	g_perf.touch_active_us = 100000;
	g_perf.touch_uclamp = 40;
	g_perf.last_input_jiffies = jiffies - HZ;
	atomic64_set(&g_perf.input_boost_cnt, 0);
	INIT_WORK(&g_perf.touch_on_work, touch_on_work_fn);
	INIT_DELAYED_WORK(&g_perf.touch_off_work, touch_off_work_fn);

	/* /proc/perfmgr hierarchy */
	p_perfmgr = proc_mkdir("perfmgr", NULL);
	if (!p_perfmgr)
		return -ENOMEM;

	proc_create("perf_ioctl", 0666, p_perfmgr, &perf_ioctl_ops);
	proc_create("perfmgr_ioctl", 0666, p_perfmgr, &perf_ioctl_ops);
	proc_create("eas_ioctl", 0666, p_perfmgr, &perf_ioctl_ops);

	p_boost_ctrl = proc_mkdir("boost_ctrl", p_perfmgr);
	if (p_boost_ctrl) {
		p_topo_ctrl = proc_mkdir("topo_ctrl", p_boost_ctrl);
		if (p_topo_ctrl) {
			proc_create_data("is_big_little", 0444, p_topo_ctrl, &ro_str_ops, "1\n");
			proc_create_data("nr_clusters", 0444, p_topo_ctrl, &ro_str_ops, "2\n");
			proc_create_data("cpus_per_cluster", 0444, p_topo_ctrl, &ro_str_ops, "4 4\n");
		}
		p_cpu_ctrl = proc_mkdir("cpu_ctrl", p_boost_ctrl);
		if (p_cpu_ctrl) {
			proc_create("perfserv_freq", 0666, p_cpu_ctrl, &perfserv_freq_ops);
			proc_create("perfserv_core", 0666, p_cpu_ctrl, &noop_ops);
			proc_create("perfserv_iso_cpu", 0666, p_cpu_ctrl, &noop_ops);
			add_int_node(p_cpu_ctrl, "cfp_up_loading", 0666, &g_perf.cfp_up, 0, 100, false);
			add_int_node(p_cpu_ctrl, "cfp_down_loading", 0666, &g_perf.cfp_down, 0, 100, false);
		}
		p_eas_ctrl = proc_mkdir("eas_ctrl", p_boost_ctrl);
		if (p_eas_ctrl) {
			add_int_node(p_eas_ctrl, "perf_ta_uclamp_min", 0666, &g_perf.ta_uclamp_min, 0, 100, true);
			add_int_node(p_eas_ctrl, "perfserv_ta_uclamp_min", 0666, &g_perf.ta_uclamp_min, 0, 100, true);
			add_int_node(p_eas_ctrl, "perf_fg_uclamp_min", 0666, &g_perf.fg_uclamp_min, 0, 100, false);
			add_int_node(p_eas_ctrl, "perf_bg_uclamp_min", 0666, &g_perf.bg_uclamp_min, 0, 100, false);
			add_int_node(p_eas_ctrl, "perf_uclamp_min", 0666, &g_perf.root_uclamp_min, 0, 100, false);
			add_int_node(p_eas_ctrl, "sched_boost", 0666, &g_perf.sched_boost, 0, 2, true);
			add_int_node(p_eas_ctrl, "perf_prefer_idle", 0666, &g_perf.prefer_idle, 0, 3, false);
			add_int_node(p_eas_ctrl, "cpu_prefer", 0666, &g_perf.cpu_prefer, 0, 3, false);
			add_int_node(p_eas_ctrl, "perfserv_ta_boost", 0666, &g_perf.ta_uclamp_min, 0, 100, true);
			add_int_node(p_eas_ctrl, "perfserv_fg_boost", 0666, &g_perf.fg_uclamp_min, 0, 100, false);
			add_int_node(p_eas_ctrl, "perfserv_bg_boost", 0666, &g_perf.bg_uclamp_min, 0, 100, false);
		}
		p_dram_ctrl = proc_mkdir("dram_ctrl", p_boost_ctrl);
		if (p_dram_ctrl)
			add_int_node(p_dram_ctrl, "ddr", 0666, &g_perf.dram_opp, -1, 2, false);
	}

	p_tchbst = proc_mkdir("tchbst", p_perfmgr);
	if (p_tchbst) {
		p_tchbst_user = proc_mkdir("user", p_tchbst);
		if (p_tchbst_user)
			proc_create("usrtch", 0666, p_tchbst_user, &usrtch_ops);
	}

	p_legacy = proc_mkdir("legacy", p_perfmgr);
	if (p_legacy) {
		proc_create("perfserv_freq", 0666, p_legacy, &perfserv_freq_ops);
		proc_create("perfserv_core", 0666, p_legacy, &noop_ops);
	}

	p_smart = proc_mkdir("smart", p_perfmgr);
	if (p_smart)
		proc_create_data("smart_turbo_support", 0444, p_smart, &ro_str_ops, "0\n");

	/* /proc/ppm hierarchy */
	p_ppm = proc_mkdir("ppm", NULL);
	if (p_ppm) {
		proc_create_data("enabled", 0444, p_ppm, &ro_str_ops, "1\n");
		proc_create_data("policy_status", 0444, p_ppm, &ro_str_ops, "USER_LIMIT: enabled\n");
		proc_create_data("dump_cluster_0_dvfs_table", 0444, p_ppm, &dvfs_table_ops, (void *)0UL);
		proc_create_data("dump_cluster_1_dvfs_table", 0444, p_ppm, &dvfs_table_ops, (void *)1UL);
		p_ppm_policy = proc_mkdir("policy", p_ppm);
		if (p_ppm_policy) {
			proc_create("userlimit_cpu_freq", 0666, p_ppm_policy, &ppm_freq_ops);
			proc_create("hard_userlimit_cpu_freq", 0666, p_ppm_policy, &ppm_freq_ops);
			proc_create("userlimit_max_cpu_freq", 0666, p_ppm_policy, &noop_ops);
			proc_create("userlimit_cpu_core", 0666, p_ppm_policy, &noop_ops);
			proc_create("userlimit_min_cpu_core", 0666, p_ppm_policy, &noop_ops);
			proc_create("userlimit_max_cpu_core", 0666, p_ppm_policy, &noop_ops);
		}
	}

	/* /proc/cpufreq */
	p_cpufreq_dir = proc_mkdir("cpufreq", NULL);
	if (p_cpufreq_dir)
		add_int_node(p_cpufreq_dir, "cpufreq_power_mode", 0666, &g_perf.power_mode, 0, 3, false);

	mutex_lock(&g_perf.lock);
	apply_limits_locked();
	mutex_unlock(&g_perf.lock);

	ret = input_register_handler(&c4_perf_input_handler);
	if (!ret)
		g_perf.input_registered = true;
	else
		pr_warn("c4-perfmgr: input_register_handler failed: %d\n", ret);

	pr_info("c4-perfmgr: MTK PowerHAL/PerfMgr/PPM + passive input CPU/GPU boost active (max 2201/1700 MHz)\n");
	return 0;
}

static void __exit c4_perfmgr_exit(void)
{
	int cl;

	WRITE_ONCE(g_perf.exiting, true);
	wake_up_interruptible_all(&g_perf.fps_wq);

	if (g_perf.input_registered) {
		input_unregister_handler(&c4_perf_input_handler);
		g_perf.input_registered = false;
	}

	cancel_work_sync(&g_perf.touch_on_work);
	cancel_delayed_work_sync(&g_perf.touch_off_work);

	proc_remove(p_cpufreq_dir);
	proc_remove(p_ppm);
	proc_remove(p_perfmgr);

	mutex_lock(&g_perf.lock);
	if (g_perf.lat_ready) {
		cpu_latency_qos_remove_request(&g_perf.lat_req);
		g_perf.lat_ready = false;
	}
	for (cl = 0; cl < 2; cl++) {
		if (g_perf.qos_ready[cl]) {
			freq_qos_remove_request(&g_perf.qos_max[cl]);
			freq_qos_remove_request(&g_perf.qos_min[cl]);
			g_perf.qos_ready[cl] = false;
		}
	}
	mutex_unlock(&g_perf.lock);
}

module_init(c4_perfmgr_init);
module_exit(c4_perfmgr_exit);

MODULE_DESCRIPTION("KeenPlus C4 MTK PowerHAL/PerfMgr/PPM + Input CPU/GPU Boost Bridge");
MODULE_LICENSE("GPL");
