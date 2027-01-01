// SPDX-License-Identifier: GPL-2.0-only
/*
 * C4 fixed LK scanout and optional OTM1282B backlight handoff.
 * Keep the link, panel timing, PWM divider, and MT6370 configuration intact.
 * The device-tree opt-in alone must never grant access to an arbitrary address.
 */
#include <linux/clk.h>
#include <linux/crc32.h>
#include <linux/hrtimer.h>
#include <linux/interrupt.h>
#include <linux/io.h>
#include <linux/leds.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/pm.h>
#include <linux/spinlock.h>
#include <linux/of_address.h>
#include <linux/of_irq.h>
#include <linux/of_reserved_mem.h>
#include <linux/platform_device.h>
#include <linux/unaligned.h>
#include <linux/wait.h>
#include <asm/simd.h>
#include <drm/drm_atomic.h>
#include <drm/drm_atomic_helper.h>
#include <drm/drm_atomic_state_helper.h>
#include <drm/drm_connector.h>
#include <drm/drm_damage_helper.h>
#include <drm/drm_drv.h>
#include <drm/drm_fourcc.h>
#include <drm/drm_framebuffer.h>
#include <drm/drm_gem_framebuffer_helper.h>
#include <drm/drm_gem_shmem_helper.h>
#include <drm/drm_modeset_helper_vtables.h>
#include <drm/drm_probe_helper.h>
#include <drm/drm_simple_kms_helper.h>
#include <drm/drm_vblank.h>
#include "c4-pwm.h"

void c4_neon_blit_rows(u8 *dst_base, u32 dst_pitch,
		       const u8 *src_base, u32 src_pitch,
		       u32 y_start, u32 y_end, bool swap_rb);

/* Exact allowlist from C4 LK and GKI boot logs, verified again at probe. */
#define C4_BASE 0x7e770000U
#define C4_SIZE 0xc90000U
#define C4_W 720U
#define C4_H 1280U
#define C4_ROW (C4_W * sizeof(u32))
#define C4_MAX_PITCH (736U * sizeof(u32))
#define C4_MAX_SCAN (C4_MAX_PITCH * C4_H)
/* LK places its CFB/boot-menu plane one aligned frame after the primary
 * plane. mtk_cfb.c uses a tight 720-pixel row and clears 720x1280x4 bytes.
 */
#define C4_CFB_OFFSET C4_MAX_SCAN
#define C4_CFB_SIZE (C4_ROW * C4_H)
#define C4_BUF1_OFFSET 0x720000U
#define C4_CLAIM_SIZE (C4_BUF1_OFFSET + C4_MAX_SCAN)
static_assert(C4_CFB_OFFSET + C4_CFB_SIZE <= C4_BUF1_OFFSET);
static_assert(C4_CLAIM_SIZE <= C4_SIZE);

#define C4_VSYNC_NS_FALLBACK 17937220ULL

#define DISP_REG_RDMA_INT_ENABLE	0x0000
#define DISP_REG_RDMA_INT_STATUS	0x0004
#define RDMA_FRAME_START_INT		BIT(1)
#define RDMA_FRAME_END_INT		BIT(2)
#define DISP_REG_RDMA_GLOBAL_CON	0x0010
#define RDMA_ENGINE_EN			BIT(0)

#define DISP_REG_OVL_EN			0x000c
#define DISP_REG_OVL_SRC_CON		0x002c
#define DISP_REG_OVL_SRC_SIZE(n)	(0x0038 + 0x20 * (n))
#define DISP_REG_OVL_PITCH(n)		(0x0044 + 0x20 * (n))
#define DISP_REG_OVL_ADDR(n)		(0x0f40 + 0x20 * (n))

#define C4_FB_CACHE_SLOTS 4

struct c4_fb_vmap_slot {
	struct drm_framebuffer *fb;
	struct iosys_map map;
	u64 last_use;
};

struct c4_display {
	struct drm_device drm;
	struct drm_simple_display_pipe pipe;
	struct drm_connector connector;
	struct drm_display_mode mode;
	void __iomem *scan;
	u32 pitch;
	u32 fps_chz;
	u64 vsync_ns;
	u32 row[C4_W];
	bool first_update;
	struct mutex fb_cache_lock;
	struct c4_fb_vmap_slot fb_cache[C4_FB_CACHE_SLOTS];
	u64 fb_cache_gen;
	struct hrtimer vblank_timer;
	spinlock_t vblank_lock;
	bool vblank_active;
	void __iomem *rdma_base;
	int rdma_irq;
	u32 rdma_base_ien;
	unsigned long hw_vsync_count;
	void __iomem *ovl_base;
	u32 ovl_layer;
	bool double_buf;
	u8 active_buf;
	u8 pending_buf;
	/* 0=idle, 1=wait RDMA_FRAME_END to program OVL_ADDR, 2=wait RDMA_FRAME_START to confirm latch */
	u8 flip_state;
	u8 sync_frames;
	u32 prev_y1;
	u32 prev_y2;
	wait_queue_head_t flip_wq;
	unsigned long hw_flip_count;
	struct c4_pwm pwm;
	spinlock_t pwm_lock;
	struct led_classdev led;
	struct platform_device *led_pdev;
};

enum {
	C4_FLIP_IDLE = 0,
	C4_FLIP_WAIT_END = 1,
	C4_FLIP_WAIT_START = 2,
};

static void c4_rdma_update_ien_locked(struct c4_display *d)
{
	u32 mask = 0;

	if (!d->rdma_base || d->rdma_irq <= 0)
		return;
	if (d->vblank_active || d->flip_state == C4_FLIP_WAIT_START)
		mask |= RDMA_FRAME_START_INT;
	if (d->flip_state == C4_FLIP_WAIT_END)
		mask |= RDMA_FRAME_END_INT;
	writel(mask, d->rdma_base + DISP_REG_RDMA_INT_ENABLE);
}

static void c4_rdma_quiesce(struct c4_display *d)
{
	unsigned long flags;

	if (d->double_buf && READ_ONCE(d->flip_state) != C4_FLIP_IDLE)
		wait_event_timeout(d->flip_wq,
				   READ_ONCE(d->flip_state) == C4_FLIP_IDLE,
				   msecs_to_jiffies(40));
	spin_lock_irqsave(&d->vblank_lock, flags);
	d->vblank_active = false;
	if (d->flip_state != C4_FLIP_IDLE && d->ovl_base) {
		u32 phys = d->pending_buf ? (C4_BASE + C4_BUF1_OFFSET) : C4_BASE;

		writel(phys, d->ovl_base + DISP_REG_OVL_ADDR(d->ovl_layer));
		d->active_buf = d->pending_buf;
		d->flip_state = C4_FLIP_IDLE;
	}
	if (d->rdma_base && d->rdma_irq > 0) {
		writel(0, d->rdma_base + DISP_REG_RDMA_INT_ENABLE);
		writel(0, d->rdma_base + DISP_REG_RDMA_INT_STATUS);
	}
	spin_unlock_irqrestore(&d->vblank_lock, flags);
	wake_up_all(&d->flip_wq);
}

#include "c4-light.h"

/* Only the R55 board DT assigns DISP_PWM to this device. The stock DTBO
 * supplies the LCD LED mode and MT6370 external PWM wiring. Missing or
 * unexpected properties must not prevent a normal scanout from probing.
 */
static void c4_pwm_probe(struct platform_device *pdev, struct c4_display *d)
{
	struct device *dev = &pdev->dev;
	struct resource *res = platform_get_resource_byname(pdev, IORESOURCE_MEM, "disp-pwm");
	struct device_node *np;
	struct clk *clk;
	void __iomem *base;
	u32 mode;
	bool ok;

	if (!res)
		return;
	if (res->start != 0x1100e000 || resource_size(res) != 0x1000)
		goto skip;
	np = of_find_node_by_path("/disp_pwm@1100e000");
	ok = np && of_device_is_compatible(np, "mediatek,mt6765-disp-pwm") &&
		!of_device_is_available(np);
	of_node_put(np);
	if (!ok)
		goto skip;
	np = of_find_node_by_path("/odm/led@6");
	ok = np && of_device_is_compatible(np, "mediatek,lcd-backlight") &&
		!of_property_read_u32(np, "led_mode", &mode) && mode == 5;
	of_node_put(np);
	if (!ok)
		goto skip;
	np = of_find_node_by_path("/mt6370_pmu_dts/bled");
	ok = np && of_device_is_compatible(np, "mediatek,mt6370_pmu_bled") &&
		of_property_read_bool(np, "mt,use_pwm");
	of_node_put(np);
	if (!ok)
		goto skip;
	base = devm_ioremap_resource(dev, res);
	if (IS_ERR(base))
		goto skip;
	/* The infracfg gate's parent is f_fdisp_pwm_ck -> disp_pwm_sel. */
	clk = devm_clk_get_enabled(dev, "disp-pwm");
	if (IS_ERR(clk)) {
		dev_warn(dev, "DISP_PWM clock unavailable: %ld\n", PTR_ERR(clk));
		return;
	}
	if (!c4_pwm_capture(&d->pwm, base))
		goto skip;
	dev_notice(dev, "C4 PWM inherited duty %u/1023\n", d->pwm.target);
	return;
skip:
	dev_warn(dev, "C4 PWM handoff unavailable, keeping LK backlight\n");
}

static irqreturn_t c4_rdma_irq_handler(int irq, void *data)
{
	struct c4_display *d = data;
	unsigned long flags;
	u32 status;
	bool active = false;
	bool flipped = false;
	bool update_ien = false;

	(void)irq;
	status = readl(d->rdma_base + DISP_REG_RDMA_INT_STATUS);
	if (!status)
		return IRQ_NONE;

	/* MTK DISP_RDMA INT_STATUS is W0C: clear only bits observed in status. */
	writel(~status, d->rdma_base + DISP_REG_RDMA_INT_STATUS);

	spin_lock_irqsave(&d->vblank_lock, flags);
	/* Handle SOF first so an already-programmed OVL_ADDR completes cleanly. */
	if (status & RDMA_FRAME_START_INT) {
		if (d->flip_state == C4_FLIP_WAIT_START) {
			d->active_buf = d->pending_buf;
			d->flip_state = C4_FLIP_IDLE;
			d->hw_flip_count++;
			flipped = true;
			update_ien = true;
		}
		active = d->vblank_active;
		if (active) {
			d->hw_vsync_count++;
			hrtimer_start(&d->vblank_timer,
				      ns_to_ktime(d->vsync_ns * 2),
				      HRTIMER_MODE_REL);
		}
	}
	/* Program OVL_ADDR at genuine VBLANK (FRAME_END), then wait for SOF latch. */
	if ((status & RDMA_FRAME_END_INT) &&
	    d->flip_state == C4_FLIP_WAIT_END && d->ovl_base) {
		u32 phys = d->pending_buf ? (C4_BASE + C4_BUF1_OFFSET) : C4_BASE;

		writel(phys, d->ovl_base + DISP_REG_OVL_ADDR(d->ovl_layer));
		d->flip_state = C4_FLIP_WAIT_START;
		/* Clear any stale SOF latched while vblank was disabled. */
		if (!d->vblank_active)
			writel(~(u32)RDMA_FRAME_START_INT,
			       d->rdma_base + DISP_REG_RDMA_INT_STATUS);
		update_ien = true;
	}
	if (update_ien)
		c4_rdma_update_ien_locked(d);
	spin_unlock_irqrestore(&d->vblank_lock, flags);

	if (flipped) {
		dev_info_once(d->drm.dev,
			      "C4 hardware OVL0 VBLANK+SOF page-flip active (layer=%u)\n",
			      d->ovl_layer);
		wake_up_all(&d->flip_wq);
	}
	if (active) {
		dev_info_once(d->drm.dev,
			      "C4 hardware DISP_RDMA0 VSYNC active (irq=%d, %u cHz, %llu ns)\n",
			      d->rdma_irq, d->fps_chz, d->vsync_ns);
		drm_crtc_handle_vblank(&d->pipe.crtc);
	}
	return IRQ_HANDLED;
}

static bool c4_ovl_try_node(struct device *dev, struct c4_display *d,
			    const char *path, const char *compat,
			    phys_addr_t expected_base, u32 max_layers)
{
	struct device_node *np;
	struct resource r;
	void __iomem *base;
	u32 en, src_con, i;
	int matched = -1;

	np = of_find_node_by_path(path);
	if (!np)
		return false;
	if (!of_device_is_compatible(np, compat) ||
	    of_address_to_resource(np, 0, &r) ||
	    r.start != expected_base || resource_size(&r) != 0x1000) {
		of_node_put(np);
		return false;
	}
	of_node_put(np);

	base = devm_ioremap(dev, r.start, resource_size(&r));
	if (!base)
		return false;

	en = readl(base + DISP_REG_OVL_EN);
	src_con = readl(base + DISP_REG_OVL_SRC_CON);
	dev_info(dev, "%s probe: en=%#x src_con=%#x\n", path, en, src_con);
	if (!(en & 1))
		return false;

	for (i = 0; i < max_layers; i++) {
		u32 addr = readl(base + DISP_REG_OVL_ADDR(i));
		u32 pitch = readl(base + DISP_REG_OVL_PITCH(i)) & 0xffff;
		u32 size = readl(base + DISP_REG_OVL_SRC_SIZE(i));

		if (src_con & BIT(i))
			dev_info(dev, "%s L%u: addr=%#x pitch=%u size=%ux%u\n",
				 path, i, addr, pitch, size & 0xffff, size >> 16);
		if ((src_con & BIT(i)) && addr == C4_BASE &&
		    pitch == d->pitch && size == ((C4_H << 16) | C4_W)) {
			if (matched >= 0) {
				dev_warn(dev, "%s multiple primary layers, disabling double-buf\n",
					 path);
				return false;
			}
			matched = i;
		}
	}
	if (matched < 0)
		return false;

	d->ovl_base = base;
	d->ovl_layer = (u32)matched;
	d->double_buf = true;
	d->active_buf = 0;
	d->flip_state = C4_FLIP_IDLE;
	d->sync_frames = 2;
	dev_info(dev, "C4 hardware double-buffering armed: %s L%u buf0=%#x buf1=%#x\n",
		 path, d->ovl_layer, C4_BASE, C4_BASE + C4_BUF1_OFFSET);
	return true;
}

static void c4_ovl_probe(struct platform_device *pdev, struct c4_display *d)
{
	struct device *dev = &pdev->dev;

	if (!d->rdma_base || d->rdma_irq <= 0)
		return;
	if (c4_ovl_try_node(dev, d, "/disp_ovl0@1400b000", "mediatek,disp_ovl0",
			    0x1400b000, 4))
		return;
	c4_ovl_try_node(dev, d, "/disp_ovl0_2l@1400c000", "mediatek,disp_ovl0_2l",
			0x1400c000, 2);
}

static void c4_rdma_probe(struct platform_device *pdev, struct c4_display *d)
{
	struct device *dev = &pdev->dev;
	struct device_node *np;
	struct resource r;
	void __iomem *base;
	u32 gcon;
	int irq, ret;

	np = of_find_node_by_path("/disp_rdma0@1400d000");
	if (!np)
		return;
	if (!of_device_is_compatible(np, "mediatek,disp_rdma0") ||
	    of_address_to_resource(np, 0, &r) ||
	    r.start != 0x1400d000 || resource_size(&r) != 0x1000) {
		of_node_put(np);
		return;
	}

	base = devm_ioremap(dev, r.start, resource_size(&r));
	if (!base) {
		of_node_put(np);
		return;
	}
	gcon = readl(base + DISP_REG_RDMA_GLOBAL_CON);
	if (!(gcon & RDMA_ENGINE_EN)) {
		dev_info(dev, "DISP_RDMA0 inactive (gcon=0x%x), using exact LK hrtimer VSYNC\n",
			 gcon);
		of_node_put(np);
		return;
	}

	irq = irq_of_parse_and_map(np, 0);
	of_node_put(np);
	if (irq <= 0)
		return;

	d->rdma_base = base;
	d->rdma_base_ien = readl(base + DISP_REG_RDMA_INT_ENABLE);
	writel(0, base + DISP_REG_RDMA_INT_ENABLE);
	writel(0, base + DISP_REG_RDMA_INT_STATUS);

	ret = devm_request_irq(dev, irq, c4_rdma_irq_handler,
			       IRQF_SHARED, "c4-rdma0-vsync", d);
	if (ret) {
		dev_warn(dev, "DISP_RDMA0 IRQ %d request failed: %d\n", irq, ret);
		d->rdma_base = NULL;
		return;
	}
	d->rdma_irq = irq;
	dev_info(dev, "DISP_RDMA0 hardware VSYNC armed (irq=%d, gcon=0x%x, lk_ien=0x%x)\n",
		 irq, gcon, d->rdma_base_ien);
}

static enum hrtimer_restart c4_vblank_timer_fn(struct hrtimer *t)
{
	struct c4_display *d = container_of(t, struct c4_display, vblank_timer);

	if (!READ_ONCE(d->vblank_active))
		return HRTIMER_NORESTART;
	drm_crtc_handle_vblank(&d->pipe.crtc);
	hrtimer_forward_now(t, ns_to_ktime(d->vsync_ns));
	return HRTIMER_RESTART;
}

static int c4_enable_vblank(struct drm_simple_display_pipe *pipe)
{
	struct c4_display *d = container_of(pipe, struct c4_display, pipe);
	unsigned long flags;
	u64 delay;

	spin_lock_irqsave(&d->vblank_lock, flags);
	d->vblank_active = true;
	if (d->rdma_base && d->rdma_irq > 0 && d->flip_state != C4_FLIP_WAIT_START)
		writel(~(u32)RDMA_FRAME_START_INT, d->rdma_base + DISP_REG_RDMA_INT_STATUS);
	c4_rdma_update_ien_locked(d);
	delay = (d->rdma_base && d->rdma_irq > 0) ? (d->vsync_ns * 2) : d->vsync_ns;
	hrtimer_start(&d->vblank_timer, ns_to_ktime(delay), HRTIMER_MODE_REL);
	spin_unlock_irqrestore(&d->vblank_lock, flags);
	return 0;
}

static void c4_disable_vblank(struct drm_simple_display_pipe *pipe)
{
	struct c4_display *d = container_of(pipe, struct c4_display, pipe);
	unsigned long flags;

	spin_lock_irqsave(&d->vblank_lock, flags);
	d->vblank_active = false;
	c4_rdma_update_ien_locked(d);
	spin_unlock_irqrestore(&d->vblank_lock, flags);
}

static void c4_consume_vblank_event(struct drm_crtc *crtc)
{
	struct drm_pending_vblank_event *event;
	unsigned long flags;

	spin_lock_irqsave(&crtc->dev->event_lock, flags);
	event = crtc->state ? crtc->state->event : NULL;
	if (event) {
		crtc->state->event = NULL;
		if (drm_crtc_vblank_get(crtc) == 0)
			drm_crtc_arm_vblank_event(crtc, event);
		else
			drm_crtc_send_vblank_event(crtc, event);
	}
	spin_unlock_irqrestore(&crtc->dev->event_lock, flags);
}

static void c4_enable(struct drm_simple_display_pipe *pipe,
		      struct drm_crtc_state *crtc_state,
		      struct drm_plane_state *plane_state)
{
	struct c4_display *d = container_of(pipe, struct c4_display, pipe);
	int idx;

	drm_crtc_vblank_on(&pipe->crtc);
	c4_consume_vblank_event(&pipe->crtc);
	if (d->first_update && plane_state && plane_state->fb &&
	    plane_state->visible && drm_dev_enter(&d->drm, &idx)) {
		c4_light_event(d, C4_FRAME, 0);
		drm_dev_exit(idx);
	}
}

static void c4_disable(struct drm_simple_display_pipe *pipe)
{
	struct c4_display *d = container_of(pipe, struct c4_display, pipe);
	int idx;

	drm_crtc_vblank_off(&pipe->crtc);
	c4_consume_vblank_event(&pipe->crtc);
	if (!drm_dev_enter(&d->drm, &idx))
		return;
	c4_light_event(d, C4_BLANK, 0);
	drm_dev_exit(idx);
}

/* LK leaves the individual atag,videolfb-* properties at their static
 * defaults on the C4. The authoritative atag,videolfb is a packed LE
 * record. The three padding bytes after the panel name are unspecified.
 */
static int c4_chosen(struct device *dev, struct c4_display *d)
{
	static const char panel[] = "otm1282b_hd720_jd4p7";
	const u8 *tag;
	u32 fps;
	int len;

	if (!of_chosen)
		return dev_err_probe(dev, -ENODEV, "no /chosen node\n");
	tag = of_get_property(of_chosen, "atag,videolfb", &len);
	if (!tag)
		return dev_err_probe(dev, -ENODEV, "no packed LK videolfb tag\n");
	if (len != 44)
		return dev_err_probe(dev, -ENODEV, "packed LK tag length is %d, expected 44\n",
				     len);
	if (get_unaligned_le64(tag) != C4_BASE)
		return dev_err_probe(dev, -ENODEV, "LK scanout base mismatch\n");
	if (get_unaligned_le32(tag + 8) != 1)
		return dev_err_probe(dev, -ENODEV, "LK did not find panel\n");

	/* LK measures refresh at boot. The captured values 5558, 5574 and
	 * 5575 are in hundredths of a hertz. Bound to 55 through 56 Hz.
	 */
	fps = get_unaligned_le32(tag + 12);
	if (fps < 5500 || fps > 5600)
		return dev_err_probe(dev, -ENODEV, "LK panel refresh mismatch (%u)\n", fps);
	if (get_unaligned_le32(tag + 16) != C4_SIZE)
		return dev_err_probe(dev, -ENODEV, "LK scanout size mismatch\n");
	if (memcmp(tag + 20, panel, sizeof(panel)))
		return dev_err_probe(dev, -ENODEV, "LK panel name mismatch\n");
	d->fps_chz = fps;
	d->vsync_ns = 100000000000ULL / fps;
	dev_info(dev, "verified packed LK tag (%d bytes, %u cHz, %llu ns)\n",
		 len, fps, d->vsync_ns);
	return 0;
}

static bool c4_reserved(void)
{
	struct device_node *root = of_find_node_by_path("/reserved-memory");
	struct device_node *np;
	struct reserved_mem *rm;
	struct resource r;
	bool found = false;

	if (!root)
		return false;
	for_each_available_child_of_node(root, np) {
		unsigned int index;
		int n = 0;

		if (sscanf(np->name, "mblock-%u-framebuffer%n", &index, &n) != 1 ||
		    !n || np->name[n])
			continue;
		rm = of_reserved_mem_lookup(np);
		if (found || !rm || rm->base != C4_BASE || rm->size != C4_SIZE ||
		    !of_device_is_compatible(np, "mediatek,framebuffer") ||
		    !of_property_read_bool(np, "no-map") ||
		    of_property_read_bool(np, "reusable") ||
		    of_address_to_resource(np, 0, &r) ||
		    r.start != C4_BASE || resource_size(&r) != C4_SIZE) {
			of_node_put(np);
			found = false;
			break;
		}
		found = true;
	}
	of_node_put(root);
	return found;
}

/* CRC32 of 13 non-blank factory logo rows, generated by logo.py. Never
 * derive pitch solely from the size of the LK scratch allocation.
 */
static const u32 row_crc[] = {
	0x1bc2ae5d, 0x7a718d3c, 0x5729ec57, 0x6d1c4dc6, 0xa9c8c05a,
	0x2edf31a8, 0xfaf99b8c, 0x365d28b7, 0x35b6b92c, 0x0e0d3570,
	0xbd8ec507, 0x770862d1, 0xe770b9fe,
};

static unsigned int c4_matches(struct c4_display *d, u32 pitch)
{
	unsigned int i, hits = 0;

	for (i = 0; i < ARRAY_SIZE(row_crc); i++) {
		memcpy_fromio(d->row, d->scan + (592 + i * 8) * pitch, C4_ROW);
		if ((crc32_le(~0U, (const u8 *)d->row, C4_ROW) ^ ~0U) == row_crc[i])
			hits++;
	}
	return hits;
}

static int c4_scanout(struct device *dev, struct c4_display *d)
{
	unsigned int raw, padded;
	int ret;

	if (!of_machine_is_compatible("keenplus,c4"))
		return dev_err_probe(dev, -ENODEV, "C4 root compatible missing\n");
	ret = c4_chosen(dev, d);
	if (ret)
		return ret;
	if (!c4_reserved())
		return dev_err_probe(dev, -ENODEV, "LK no-map reservation mismatch\n");
	if (!devm_request_mem_region(dev, C4_BASE, C4_CLAIM_SIZE, dev_name(dev)))
		return dev_err_probe(dev, -EBUSY, "framebuffer already claimed\n");

	d->scan = devm_ioremap_wc(dev, C4_BASE, C4_CLAIM_SIZE);
	if (!d->scan)
		return -ENOMEM;
	raw = c4_matches(d, C4_ROW);
	padded = c4_matches(d, C4_MAX_PITCH);
	dev_info(dev, "LK logo matches (2880, 2944) = (%u, %u) of %zu\n",
		 raw, padded, ARRAY_SIZE(row_crc));
	if (raw == ARRAY_SIZE(row_crc) && padded == 0)
		d->pitch = C4_ROW;
	else if (padded == ARRAY_SIZE(row_crc) && raw == 0)
		d->pitch = C4_MAX_PITCH;
	else
		return dev_err_probe(dev, -ENODEV, "unverified LK scanout, refusing writes\n");
	return 0;
}

/* Logical mode template; clock is tuned at probe to LK's exact cHz refresh. */
static const struct drm_display_mode c4_mode_template = {
	DRM_MODE_INIT(56, 720, 1280, 0, 0)
};

static int c4_modes(struct drm_connector *connector)
{
	struct c4_display *d = container_of(connector, struct c4_display, connector);
	struct drm_display_mode *mode = drm_mode_duplicate(connector->dev, &d->mode);

	if (!mode)
		return 0;
	mode->type = DRM_MODE_TYPE_DRIVER | DRM_MODE_TYPE_PREFERRED;
	drm_mode_set_name(mode);
	drm_mode_probed_add(connector, mode);
	return 1;
}

static const struct drm_connector_helper_funcs c4_connector_helper = {
	.get_modes = c4_modes,
};

static const struct drm_connector_funcs c4_connector_ops = {
	.fill_modes = drm_helper_probe_single_connector_modes,
	.destroy = drm_connector_cleanup,
	.reset = drm_atomic_helper_connector_reset,
	.atomic_duplicate_state = drm_atomic_helper_connector_duplicate_state,
	.atomic_destroy_state = drm_atomic_helper_connector_destroy_state,
};

static enum drm_mode_status c4_valid(struct drm_simple_display_pipe *pipe,
				     const struct drm_display_mode *mode)
{
	struct c4_display *d = container_of(pipe, struct c4_display, pipe);

	return drm_mode_equal(mode, &d->mode) ? MODE_OK : MODE_BAD;
}

static int c4_check(struct drm_simple_display_pipe *pipe, struct drm_plane_state *ps,
		    struct drm_crtc_state *cs)
{
	struct drm_framebuffer *fb = ps->fb;
	struct drm_gem_object *obj = drm_gem_fb_get_obj(fb, 0);

	if (!obj || obj->import_attach || fb->width != C4_W || fb->height != C4_H ||
	    fb->format->num_planes != 1 || fb->format->cpp[0] != 4 ||
	    fb->modifier != DRM_FORMAT_MOD_LINEAR || fb->offsets[0] ||
	    fb->pitches[0] < C4_ROW || !IS_ALIGNED(fb->pitches[0], 4) ||
	    (u64)(C4_H - 1) * fb->pitches[0] + C4_ROW > obj->size ||
	    ps->src_x || ps->src_y || ps->src_w != (C4_W << 16) ||
	    ps->src_h != (C4_H << 16))
		return -EINVAL;
	return 0;
}

static int c4_fb_vmap_cached_locked(struct c4_display *d,
				    struct drm_framebuffer *fb,
				    struct iosys_map *out)
{
	int i, free_idx = -1, lru_idx = 0;
	u64 oldest = U64_MAX;
	int ret;

	for (i = 0; i < C4_FB_CACHE_SLOTS; i++) {
		if (d->fb_cache[i].fb == fb) {
			d->fb_cache[i].last_use = ++d->fb_cache_gen;
			*out = d->fb_cache[i].map;
			return 0;
		}
		if (!d->fb_cache[i].fb && free_idx < 0)
			free_idx = i;
		if (d->fb_cache[i].fb && d->fb_cache[i].last_use < oldest) {
			oldest = d->fb_cache[i].last_use;
			lru_idx = i;
		}
	}

	if (free_idx < 0) {
		drm_gem_fb_vunmap(d->fb_cache[lru_idx].fb, &d->fb_cache[lru_idx].map);
		d->fb_cache[lru_idx].fb = NULL;
		memset(&d->fb_cache[lru_idx].map, 0, sizeof(d->fb_cache[lru_idx].map));
		free_idx = lru_idx;
	}

	ret = drm_gem_fb_vmap(fb, &d->fb_cache[free_idx].map, NULL);
	if (ret)
		return ret;

	d->fb_cache[free_idx].fb = fb;
	d->fb_cache[free_idx].last_use = ++d->fb_cache_gen;
	*out = d->fb_cache[free_idx].map;
	return 0;
}

static void c4_fb_cache_evict(struct c4_display *d, struct drm_framebuffer *fb)
{
	int i;

	mutex_lock(&d->fb_cache_lock);
	for (i = 0; i < C4_FB_CACHE_SLOTS; i++) {
		if (d->fb_cache[i].fb && (!fb || d->fb_cache[i].fb == fb)) {
			drm_gem_fb_vunmap(d->fb_cache[i].fb, &d->fb_cache[i].map);
			d->fb_cache[i].fb = NULL;
			memset(&d->fb_cache[i].map, 0, sizeof(d->fb_cache[i].map));
		}
	}
	mutex_unlock(&d->fb_cache_lock);
}

static void c4_fb_destroy(struct drm_framebuffer *fb)
{
	struct c4_display *d = container_of(fb->dev, struct c4_display, drm);

	c4_fb_cache_evict(d, fb);
	drm_gem_fb_destroy(fb);
}

static void c4_blit_band(struct c4_display *d, void __iomem *dst,
			 const void *src_base, u32 src_pitch,
			 u32 y_start, u32 y_end, bool swap_rb)
{
	unsigned int x, y;

	if (y_start >= y_end)
		return;
	if (may_use_simd()) {
		scoped_ksimd()
			c4_neon_blit_rows((u8 __force *)dst, d->pitch,
					  src_base, src_pitch,
					  y_start, y_end, swap_rb);
	} else {
		for (y = y_start; y < y_end; y++) {
			const u32 *src = src_base + (size_t)y * src_pitch;

			for (x = 0; x < C4_W; x++) {
				u32 c = src[x];

				if (swap_rb)
					c = (c & 0xff00) | ((c & 255) << 16) | ((c >> 16) & 255);
				d->row[x] = c | 0xff000000;
			}
			memcpy_toio(dst + (size_t)y * d->pitch, d->row, C4_ROW);
		}
	}
}

static void c4_update(struct drm_simple_display_pipe *pipe,
		      struct drm_plane_state *old)
{
	struct c4_display *d = container_of(pipe, struct c4_display, pipe);
	struct drm_plane_state *ps = pipe->plane.state;
	struct drm_framebuffer *fb = ps->fb;
	struct drm_rect rect;
	struct iosys_map map = {};
	void __iomem *dst;
	u32 y_start = 0, y_end = C4_H;
	u8 back_buf = 0;
	bool swap_rb, use_db;
	unsigned long flags;
	int idx, ret;

	if (!fb || !ps->visible || !drm_dev_enter(&d->drm, &idx))
		return;
	if (d->first_update && old && old->fb) {
		if (!drm_atomic_helper_damage_merged(old, ps, &rect))
			goto out;
		y_start = clamp_t(u32, rect.y1, 0, C4_H);
		y_end = clamp_t(u32, rect.y2, 0, C4_H);
		if (y_start >= y_end)
			goto out;
	}

	use_db = d->double_buf;
	if (use_db) {
		/*
		 * Wait until any in-flight flip has been both programmed at
		 * VBLANK and latched at SOF before reusing the other buffer.
		 */
		if (READ_ONCE(d->flip_state) != C4_FLIP_IDLE)
			wait_event_timeout(d->flip_wq,
					   READ_ONCE(d->flip_state) == C4_FLIP_IDLE,
					   msecs_to_jiffies(50));
		spin_lock_irqsave(&d->vblank_lock, flags);
		if (d->flip_state != C4_FLIP_IDLE) {
			back_buf = d->pending_buf;
			d->sync_frames = 2;
		} else {
			back_buf = 1 - d->active_buf;
		}
		spin_unlock_irqrestore(&d->vblank_lock, flags);
		dst = back_buf ? (d->scan + C4_BUF1_OFFSET) : d->scan;
	} else {
		dst = d->scan;
	}

	mutex_lock(&d->fb_cache_lock);
	ret = c4_fb_vmap_cached_locked(d, fb, &map);
	if (ret) {
		mutex_unlock(&d->fb_cache_lock);
		dev_err_ratelimited(d->drm.dev, "GEM vmap failed %d\n", ret);
		goto out;
	}
	if (WARN_ON_ONCE(map.is_iomem || !map.vaddr)) {
		mutex_unlock(&d->fb_cache_lock);
		goto out;
	}

	swap_rb = fb->format->format == DRM_FORMAT_ABGR8888 ||
		  fb->format->format == DRM_FORMAT_XBGR8888;

	if (use_db) {
		if (d->sync_frames > 0) {
			c4_blit_band(d, dst, map.vaddr, fb->pitches[0],
				     0, C4_H, swap_rb);
			d->sync_frames--;
		} else if (d->prev_y1 >= d->prev_y2 ||
			   (y_start <= d->prev_y2 && d->prev_y1 <= y_end)) {
			u32 lo = (d->prev_y1 < d->prev_y2) ?
				 min(y_start, d->prev_y1) : y_start;
			u32 hi = (d->prev_y1 < d->prev_y2) ?
				 max(y_end, d->prev_y2) : y_end;

			c4_blit_band(d, dst, map.vaddr, fb->pitches[0],
				     lo, hi, swap_rb);
		} else {
			c4_blit_band(d, dst, map.vaddr, fb->pitches[0],
				     d->prev_y1, d->prev_y2, swap_rb);
			c4_blit_band(d, dst, map.vaddr, fb->pitches[0],
				     y_start, y_end, swap_rb);
		}
		d->prev_y1 = y_start;
		d->prev_y2 = y_end;
	} else {
		c4_blit_band(d, dst, map.vaddr, fb->pitches[0],
			     y_start, y_end, swap_rb);
	}
	mutex_unlock(&d->fb_cache_lock);
	/* LK's CFB draws the Orange State text into a separate OVL plane at
	 * base + one aligned frame. Clear that plane like LK's video_clear_screen
	 * so its per-pixel alpha is transparent after Android takes over scanout.
	 */
	if (!d->first_update) {
		memset_io(d->scan + C4_CFB_OFFSET, 0, C4_CFB_SIZE);
		dev_info(d->drm.dev, "cleared LK CFB plane at +%#zx (%#zx bytes)\n",
			 C4_CFB_OFFSET, C4_CFB_SIZE);
	}
	/* Complete all write-combined stores before exposing the buffer to OVL0. */
	wmb();
	if (use_db) {
		spin_lock_irqsave(&d->vblank_lock, flags);
		d->pending_buf = back_buf;
		d->flip_state = C4_FLIP_WAIT_END;
		/* Clear any stale FRAME_END latched while idle so we never flip mid-scanout. */
		if (d->rdma_base)
			writel(~(u32)RDMA_FRAME_END_INT, d->rdma_base + DISP_REG_RDMA_INT_STATUS);
		c4_rdma_update_ien_locked(d);
		spin_unlock_irqrestore(&d->vblank_lock, flags);
		/* On wake from blank, wait for VBLANK+SOF so the new frame is live before lighting PWM. */
		if (pipe->crtc.state->active && !READ_ONCE(d->pwm.active))
			wait_event_timeout(d->flip_wq,
					   READ_ONCE(d->flip_state) == C4_FLIP_IDLE,
					   msecs_to_jiffies(40));
	}
	/* Re-enable only after a valid post-blank frame has been copied. */
	if (pipe->crtc.state->active)
		c4_light_event(d, C4_FRAME, 0);
	if (!d->first_update) {
		d->first_update = true;
		dev_info(d->drm.dev, "first DRM frame copied, format %p4cc, pitch %u\n",
			 &fb->format->format, d->pitch);
	}
out:
	drm_dev_exit(idx);
}

static const struct drm_simple_display_pipe_funcs c4_pipe_ops = {
	.enable = c4_enable,
	.disable = c4_disable,
	.mode_valid = c4_valid,
	.check = c4_check,
	.update = c4_update,
	.enable_vblank = c4_enable_vblank,
	.disable_vblank = c4_disable_vblank,
};
static const u32 c4_formats[] = {
	DRM_FORMAT_XRGB8888, DRM_FORMAT_ARGB8888,
	DRM_FORMAT_XBGR8888, DRM_FORMAT_ABGR8888,
};

static const struct drm_framebuffer_funcs c4_fb_ops = {
	.create_handle = drm_gem_fb_create_handle,
	.destroy = c4_fb_destroy,
	.dirty = drm_atomic_helper_dirtyfb,
};

static struct drm_framebuffer *
c4_fb_create(struct drm_device *drm, struct drm_file *file,
	     const struct drm_format_info *info, const struct drm_mode_fb_cmd2 *cmd)
{
	return drm_gem_fb_create_with_funcs(drm, file, info, cmd, &c4_fb_ops);
}

static void c4_commit_tail(struct drm_atomic_state *state)
{
	struct drm_device *dev = state->dev;
	struct drm_crtc *crtc;
	struct drm_crtc_state *new_crtc_state;
	int i;

	drm_atomic_helper_commit_modeset_disables(dev, state);
	drm_atomic_helper_commit_planes(dev, state, 0);
	drm_atomic_helper_commit_modeset_enables(dev, state);

	for_each_new_crtc_in_state(state, crtc, new_crtc_state, i) {
		(void)new_crtc_state;
		c4_consume_vblank_event(crtc);
	}

	drm_atomic_helper_commit_hw_done(state);
	/* c4_update() synchronously copies all pixels into LK VRAM and runs wmb()
	 * before returning; the GEM framebuffer is never read by scanout DMA, so
	 * blocking SETCRTC for an extra VBLANK would halve effective framerate.
	 */
	drm_atomic_helper_cleanup_planes(dev, state);
}

static const struct drm_mode_config_helper_funcs c4_mode_config_helpers = {
	.atomic_commit_tail = c4_commit_tail,
};

static const struct drm_mode_config_funcs c4_config_ops = {
	.fb_create = c4_fb_create,
	.atomic_check = drm_atomic_helper_check,
	.atomic_commit = drm_atomic_helper_commit,
};

DEFINE_DRM_GEM_FOPS(c4_fops);
static const struct drm_driver c4_driver = {
	.dumb_create = drm_gem_shmem_dumb_create,
	.driver_features = DRIVER_GEM | DRIVER_MODESET | DRIVER_ATOMIC,
	.fops = &c4_fops,
	.name = "c4-lk-drm",
	.desc = "C4 fixed LK scanout with backlight handoff",
	.major = 1,
	.minor = 6,
};

static int c4_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct drm_device *drm;
	struct c4_display *d;
	int ret;

	d = devm_drm_dev_alloc(dev, &c4_driver, struct c4_display, drm);
	if (IS_ERR(d))
		return PTR_ERR(d);
	drm = &d->drm;
	platform_set_drvdata(pdev, d);
	d->vsync_ns = C4_VSYNC_NS_FALLBACK;
	spin_lock_init(&d->vblank_lock);
	init_waitqueue_head(&d->flip_wq);
	mutex_init(&d->fb_cache_lock);
	ret = c4_scanout(dev, d);
	if (ret)
		return ret;
	d->mode = c4_mode_template;
	if (d->fps_chz)
		d->mode.clock = DIV_ROUND_CLOSEST_ULL((u64)d->mode.htotal *
						      d->mode.vtotal * d->fps_chz,
						      100000ULL);
	ret = drmm_mode_config_init(drm);
	if (ret)
		return ret;
	drm->mode_config.min_width = drm->mode_config.max_width = C4_W;
	drm->mode_config.min_height = drm->mode_config.max_height = C4_H;
	drm->mode_config.preferred_depth = 24;
	drm->mode_config.funcs = &c4_config_ops;
	drm->mode_config.helper_private = &c4_mode_config_helpers;
	ret = drm_connector_init(drm, &d->connector, &c4_connector_ops, DRM_MODE_CONNECTOR_DSI);
	if (ret)
		return ret;
	drm_connector_helper_add(&d->connector, &c4_connector_helper);
	ret = drm_simple_display_pipe_init(drm, &d->pipe, &c4_pipe_ops,
					   c4_formats, ARRAY_SIZE(c4_formats), NULL,
					   &d->connector);
	if (ret)
		return ret;
	drm_plane_enable_fb_damage_clips(&d->pipe.plane);
	hrtimer_setup(&d->vblank_timer, c4_vblank_timer_fn,
		      CLOCK_MONOTONIC, HRTIMER_MODE_REL);
	ret = drm_vblank_init(drm, 1);
	if (ret)
		return ret;
	c4_rdma_probe(pdev, d);
	c4_ovl_probe(pdev, d);
	drm_mode_config_reset(drm);
	spin_lock_init(&d->pwm_lock);
	c4_pwm_probe(pdev, d);
	ret = drm_dev_register(drm, 0);
	if (!ret) {
		c4_led_register(d);
		dev_info(dev, "verified 720x1280 LK scanout, pitch %u, waiting for DRM commit\n",
			 d->pitch);
	}
	return ret;
}

static void c4_remove(struct platform_device *pdev)
{
	struct c4_display *d = platform_get_drvdata(pdev);

	c4_rdma_quiesce(d);
	if (d->ovl_base)
		writel(C4_BASE, d->ovl_base + DISP_REG_OVL_ADDR(d->ovl_layer));
	hrtimer_cancel(&d->vblank_timer);
	c4_led_remove(d);
	c4_fb_cache_evict(d, NULL);
	drm_dev_unplug(&d->drm);
	drm_atomic_helper_shutdown(&d->drm);
}

static const struct of_device_id c4_of[] = {
	{ .compatible = "keenplus,c4-lk-framebuffer" },
	{}
};
MODULE_DEVICE_TABLE(of, c4_of);

static struct platform_driver c4_platform_driver = {
	.driver = {
		.name = "c4-lk-drm",
		.of_match_table = c4_of,
		.pm = pm_sleep_ptr(&c4_pm_ops),
	},
	.probe = c4_probe,
	.remove = c4_remove,
};
module_platform_driver(c4_platform_driver);
MODULE_LICENSE("GPL");
MODULE_DESCRIPTION("Guarded DRM output and backlight control for KeenPlus C4 LK");
