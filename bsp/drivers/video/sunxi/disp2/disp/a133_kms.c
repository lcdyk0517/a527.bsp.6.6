// SPDX-License-Identifier: GPL-2.0-only
/* Fixed-mode KMS client of disp2. Only disp2 programs DE, TCON and DSI. */
#include <linux/dma-fence.h>
#include <linux/of.h>
#include <drm/drm_atomic.h>
#include <drm/drm_atomic_helper.h>
#include <drm/drm_drv.h>
#include <drm/drm_fb_dma_helper.h>
#include <drm/drm_fourcc.h>
#include <drm/drm_framebuffer.h>
#include <drm/drm_gem_dma_helper.h>
#include <drm/drm_gem_framebuffer_helper.h>
#include <drm/drm_modeset_helper.h>
#include <drm/drm_probe_helper.h>
#include <drm/drm_simple_kms_helper.h>
#include <drm/drm_vblank.h>

#include "a133_kms.h"

#ifdef CONFIG_AW_DISP2_TSP_KMS_ROTATE
#include "tsp_rot.h"
#endif

struct a133_kms {
	struct drm_device drm;
	struct drm_simple_display_pipe pipe;
	struct drm_connector connector;
	struct drm_display_mode mode;
	u16 panel_width, panel_height;
	bool rotate;
#ifdef CONFIG_AW_DISP2_TSP_KMS_ROTATE
	struct tsp_rot rot;
#endif
	struct completion latched;
	/* Keep both possible scanout buffers mapped on a failed commit. */
	struct drm_framebuffer *front, *failed;
	bool fault;
	/* irq_lock serializes arming, sampling and teardown. */
	bool pending;
	/* Only on-time disp2 callbacks reach a133_kms_vblank(). */
	unsigned int callbacks, vblanks, readbacks;
	struct drm_pending_vblank_event *event;
	u32 target;
#ifdef CONFIG_AW_DISP2_A133_KMS_ONLY
	bool boot_seen, boot_checked, reclaim_logo;
#else
	u32 fb0;
#endif
	bool vblank_ref;
};

static DEFINE_SPINLOCK(irq_lock);
static struct a133_kms *display;
static struct a133_kms *active;

/*
 * Mirror disp_lcd.c's porch convention. disp2 still owns the real timing.
 * On the Smart Pro transpose both axes for the logical KMS mode, preserving
 * the exact pixel clock, pixels per frame and vblank rate.
 */
static int a133_mode_init(struct a133_kms *v, struct device *dev)
{
	struct drm_display_mode *m = &v->mode;
	struct device_node *lcd;
	u32 map[4], x, y, ht, vt, hbp, vbp, hspw, vspw, mhz, degree;
	bool boot_gui = of_machine_is_compatible("powkiddy,v20");
	int ret;

	if (boot_gui || of_machine_is_compatible("powkiddy,v90s")) {
		v->panel_width = 640;
		v->panel_height = 480;
		m->width_mm = 70;
		m->height_mm = 53;
	} else if (of_machine_is_compatible("trimui,brick")) {
		v->panel_width = 1024;
		v->panel_height = 768;
	} else if (of_machine_is_compatible("trimui,smart-pro")) {
		if (!IS_ENABLED(CONFIG_AW_DISP2_TSP_KMS_ROTATE))
			return -EOPNOTSUPP;
		if (of_property_read_u32(dev->of_node, "fb0_rot_degree", &degree) || degree != 3)
			return -EINVAL;
		v->panel_width = 720;
		v->panel_height = 1280;
		v->rotate = true;
	} else {
		return -ENODEV;
	}
#ifdef CONFIG_AW_DISP2_A133_KMS_ONLY
	/* Only V20 has a verified U-Boot GUI reservation contract. */
	v->boot_checked = !boot_gui;
#endif

	if (of_property_read_u32_array(dev->of_node, "fb0_map", map, ARRAY_SIZE(map)) ||
	    map[0] || map[1] != 1 || map[2] || map[3] != 16)
		return -EINVAL;
	lcd = of_find_compatible_node(NULL, NULL, "allwinner,sunxi-lcd0");
	if (!lcd)
		return -ENODEV;
	ret = !of_device_is_available(lcd) ||
	      of_property_read_u32(lcd, "lcd_x", &x) ||
	      of_property_read_u32(lcd, "lcd_y", &y) ||
	      of_property_read_u32(lcd, "lcd_ht", &ht) ||
	      of_property_read_u32(lcd, "lcd_vt", &vt) ||
	      of_property_read_u32(lcd, "lcd_hbp", &hbp) ||
	      of_property_read_u32(lcd, "lcd_vbp", &vbp) ||
	      of_property_read_u32(lcd, "lcd_hspw", &hspw) ||
	      of_property_read_u32(lcd, "lcd_vspw", &vspw) ||
	      of_property_read_u32(lcd, "lcd_dclk_freq", &mhz);
	of_node_put(lcd);
	if (ret || x != v->panel_width || y != v->panel_height ||
	    !mhz || mhz > 300 || ht > U16_MAX || vt > U16_MAX ||
	    ht <= x || vt <= y || hbp >= ht - x || vbp >= vt - y ||
	    !hspw || !vspw || hspw > hbp || vspw > vbp)
		return -EINVAL;
	if (v->rotate) {
		swap(x, y);
		swap(ht, vt);
		swap(hbp, vbp);
		swap(hspw, vspw);
	}
	m->type = DRM_MODE_TYPE_DRIVER;
	m->clock = mhz * 1000;
	m->hdisplay = x;
	m->hsync_start = ht - hbp;
	m->hsync_end = m->hsync_start + hspw;
	m->htotal = ht;
	m->vdisplay = y;
	m->vsync_start = vt - vbp;
	m->vsync_end = m->vsync_start + vspw;
	m->vtotal = vt;
	drm_mode_set_name(m);
	return 0;
}

static u32 fb_addr(struct drm_framebuffer *fb)
{
	return fb ? drm_fb_dma_get_gem_obj(fb, 0)->dma_addr : 0;
}

void a133_kms_vblank(void)
{
	struct a133_kms *v;
	unsigned long flags;
	u32 addr;

	spin_lock_irqsave(&irq_lock, flags);
	v = active;
	if (!v)
		goto out;

	if (v->pending)
		v->callbacks++;
	if (!drm_crtc_handle_vblank(&v->pipe.crtc) || !v->pending)
		goto out;
	v->vblanks++;
	if (!de_rtmx_a133_readback(&addr))
		goto out;
	v->readbacks++;

#ifdef CONFIG_AW_DISP2_A133_KMS_ONLY
	/* A zero target requires the VI1 enable bit to have cleared. */
	if (addr != v->target)
		goto out;
	if (addr && !v->boot_checked) {
		/* Wait one more confirmed frame before reusing boot GUI pages. */
		if (!v->boot_seen) {
			v->boot_seen = true;
			goto out;
		}
		v->boot_checked = true;
		v->reclaim_logo = de_rtmx_a133_exclusive();
	}
#else
	/* On disable, fbdev may be blank or showing either page. */
	if (v->target ? addr != v->target :
	    (addr && addr != v->fb0 && addr != v->fb0 + A133_LEGACY_PAGE_SIZE))
		goto out;
#endif

	/* Preserve the sequence and timestamp of this specific interrupt. */
	if (v->event) {
		spin_lock(&v->drm.event_lock);
		drm_crtc_send_vblank_event(&v->pipe.crtc, v->event);
		spin_unlock(&v->drm.event_lock);
		v->event = NULL;
	}
	v->pending = false;
	complete(&v->latched);
out:
	spin_unlock_irqrestore(&irq_lock, flags);
}

static int a133_present(struct a133_kms *v, struct drm_framebuffer *fb,
		       struct drm_pending_vblank_event *event, bool *timed_out)
{
	unsigned long flags;
	u32 addr = fb_addr(fb);
	int ret = 0;

	if (fb && READ_ONCE(v->fault))
		return -EIO;
#ifdef CONFIG_AW_DISP2_TSP_KMS_ROTATE
	if (fb && v->rotate) {
		/*
		 * Atomic tails are serialized. The last target is still live
		 * until VI1 readback confirms the opposite page (or disable).
		 * A failed flip blocks both pages until a confirmed blank.
		 */
		u32 dst = v->rot.dma[v->target == v->rot.dma[0]];

		ret = tsp_rot_blit(addr, dst);
		if (ret)
			return ret;
		addr = dst;
	}
#endif
#ifdef CONFIG_AW_DISP2_A133_KMS_ONLY
	ret = a133_disp_set(addr, v->panel_width, v->panel_height);
#else
	ret = a133_disp_set(addr);
#endif
	if (ret)
		return -EIO;
	if (v->front && fb)
		a133_kms_stage();

	spin_lock_irqsave(&irq_lock, flags);
	reinit_completion(&v->latched);
	v->target = addr;
#ifdef CONFIG_AW_DISP2_A133_KMS_ONLY
	v->boot_seen = false;
#endif
	v->event = event;
	v->callbacks = 0;
	v->vblanks = 0;
	v->readbacks = 0;
	v->pending = true;
	spin_unlock_irqrestore(&irq_lock, flags);

	if (!wait_for_completion_timeout(&v->latched, msecs_to_jiffies(150))) {
		spin_lock_irqsave(&irq_lock, flags);
		/* A matching interrupt may have won the race with the timer. */
		if (v->pending) {
			v->pending = false;
			v->event = NULL;
			*timed_out = true;
			ret = -ETIMEDOUT;
		}
		spin_unlock_irqrestore(&irq_lock, flags);
	}
	return ret;
}

static void a133_commit(struct a133_kms *v, struct drm_framebuffer *fb)
{
	struct drm_crtc *crtc = &v->pipe.crtc;
	struct drm_pending_vblank_event *event = crtc->state->event;
	bool timed_out = false;
	int err;

	crtc->state->event = NULL;
	err = a133_present(v, fb, event, &timed_out);
	if (err) {
		/* A pre-arm error (including a G2D timeout) has no valid samples.
		 * Once pending is cleared the counters stay frozen until the next
		 * serialized commit. Keep logging outside irq_lock.
		 */
		if (timed_out)
			drm_err(&v->drm,
				"unconfirmed disp2 scanout (%d), retaining buffers: %s callbacks=%u vblanks=%u readbacks=%u\n",
				err, !fb ? "disable" : v->front ? "flip" : "enable",
				v->callbacks, v->vblanks, v->readbacks);
		else
			drm_err(&v->drm, "disp2 submission failed (%d), retaining buffers\n", err);
		if (!READ_ONCE(v->fault))
			drm_framebuffer_assign(&v->failed, fb);
		WRITE_ONCE(v->fault, true);
		/* Unblock the atomic helpers, but never report a successful flip. */
		if (event) {
			struct drm_pending_event *e = &event->base;

			if (e->fence) {
				dma_fence_set_error(e->fence, err);
				dma_fence_signal(e->fence);
			}
			if (e->completion) {
				complete_all(e->completion);
				e->completion_release(e->completion);
			}
			drm_event_cancel_free(&v->drm, e);
		}
		return;
	}
#ifdef CONFIG_AW_DISP2_A133_KMS_ONLY
	if (v->reclaim_logo) {
		v->reclaim_logo = false;
		a133_reclaim_logo(v->target);
	}
#endif
	drm_framebuffer_assign(&v->front, fb);
	drm_framebuffer_assign(&v->failed, NULL);
	WRITE_ONCE(v->fault, false);
}

static enum drm_mode_status a133_valid(struct drm_simple_display_pipe *pipe,
				      const struct drm_display_mode *mode)
{
	struct a133_kms *v = container_of(pipe, struct a133_kms, pipe);

	return drm_mode_equal(mode, &v->mode) ? MODE_OK : MODE_BAD;
}

static int a133_check(struct drm_device *drm, struct drm_atomic_state *state)
{
	struct a133_kms *v = container_of(drm, struct a133_kms, drm);
	struct drm_plane_state *s;
	struct drm_crtc_state *cs;
	struct drm_framebuffer *fb;
	dma_addr_t addr;
	int ret;

	ret = drm_atomic_helper_check(drm, state);
	if (ret)
		return ret;
	cs = drm_atomic_get_new_crtc_state(state, &v->pipe.crtc);
	if (!cs || !cs->active)
		return 0;
	if (READ_ONCE(v->fault))
		return -EIO;
	s = drm_atomic_get_new_plane_state(state, &v->pipe.plane);
	if (!s || !s->visible || !s->fb)
		return -EINVAL;
	fb = s->fb;
	addr = drm_fb_dma_get_gem_obj(fb, 0)->dma_addr;
	if (fb->width != v->mode.hdisplay || fb->height != v->mode.vdisplay ||
	    fb->pitches[0] != fb->width * 4 || fb->offsets[0] ||
	    fb->modifier != DRM_FORMAT_MOD_LINEAR || s->src_x || s->src_y ||
	    !addr || !IS_ALIGNED(addr, 4) || addr > U32_MAX - fb->pitches[0] * fb->height + 1)
		return -EINVAL;
	return 0;
}

static void a133_enable(struct drm_simple_display_pipe *pipe, struct drm_crtc_state *cs,
		       struct drm_plane_state *ps)
{
	struct a133_kms *v = container_of(pipe, struct a133_kms, pipe);
	unsigned long flags;

	drm_crtc_vblank_on(&pipe->crtc);
	v->vblank_ref = !drm_crtc_vblank_get(&pipe->crtc);
	spin_lock_irqsave(&irq_lock, flags);
	if (v->vblank_ref)
		active = v;
	spin_unlock_irqrestore(&irq_lock, flags);
}

static void a133_disable(struct drm_simple_display_pipe *pipe)
{
	struct a133_kms *v = container_of(pipe, struct a133_kms, pipe);
	unsigned long flags;

	/* An active-to-active modeset must leave the event for update. */
	if (!pipe->crtc.state->active)
		a133_commit(v, NULL);
	spin_lock_irqsave(&irq_lock, flags);
	active = NULL;
	spin_unlock_irqrestore(&irq_lock, flags);
	if (v->vblank_ref)
		drm_crtc_vblank_put(&pipe->crtc);
	drm_crtc_vblank_off(&pipe->crtc);
}

static void a133_update(struct drm_simple_display_pipe *pipe, struct drm_plane_state *old)
{
	a133_commit(container_of(pipe, struct a133_kms, pipe), pipe->plane.state->fb);
}

static const struct drm_simple_display_pipe_funcs pipe_funcs = {
	.mode_valid = a133_valid,
	.enable = a133_enable,
	.disable = a133_disable,
	.update = a133_update,
};

/* As in commit_tail_rpm, but update and disable already wait for readback. */
static void a133_tail(struct drm_atomic_state *state)
{
	drm_atomic_helper_commit_modeset_disables(state->dev, state);
	drm_atomic_helper_commit_modeset_enables(state->dev, state);
	drm_atomic_helper_commit_planes(state->dev, state, DRM_PLANE_COMMIT_ACTIVE_ONLY);
	drm_atomic_helper_commit_hw_done(state);
	drm_atomic_helper_cleanup_planes(state->dev, state);
}

static const struct drm_mode_config_helper_funcs helpers = {
	.atomic_commit_tail = a133_tail,
};

static const struct drm_mode_config_funcs config_funcs = {
	.fb_create = drm_gem_fb_create,
	.atomic_check = a133_check,
	.atomic_commit = drm_atomic_helper_commit,
};

static int a133_modes(struct drm_connector *connector)
{
	struct a133_kms *v = container_of(connector, struct a133_kms, connector);

	return drm_connector_helper_get_modes_fixed(connector, &v->mode);
}

static const struct drm_connector_helper_funcs connector_helpers = {
	.get_modes = a133_modes,
};

static const struct drm_connector_funcs connector_funcs = {
	.reset = drm_atomic_helper_connector_reset,
	.fill_modes = drm_helper_probe_single_connector_modes,
	.destroy = drm_connector_cleanup,
	.atomic_duplicate_state = drm_atomic_helper_connector_duplicate_state,
	.atomic_destroy_state = drm_atomic_helper_connector_destroy_state,
};

DEFINE_DRM_GEM_DMA_FOPS(a133_fops);

static const struct drm_driver a133_driver = {
	.driver_features = DRIVER_GEM | DRIVER_MODESET | DRIVER_ATOMIC,
	.fops = &a133_fops,
	DRM_GEM_DMA_DRIVER_OPS,
	.name = "a133-kms",
	.desc = "A133 disp2 fixed-mode KMS",
	.date = "20261226",
	.major = 1,
};

int a133_kms_init(struct device *dev)
{
	static const u32 formats[] = { DRM_FORMAT_XRGB8888 };
	struct drm_device *drm;
	struct a133_kms *v;
	int ret;

	/* Use the actual display DMA/IOMMU domain, not the GPU's device. */
	v = devm_drm_dev_alloc(dev, &a133_driver, struct a133_kms, drm);
	if (IS_ERR(v))
		return PTR_ERR(v);
	ret = a133_mode_init(v, dev);
	if (ret)
		return ret;

#ifndef CONFIG_AW_DISP2_A133_KMS_ONLY
	v->fb0 = a133_fb_base();
	if (!v->fb0)
		return -ENODEV;
#endif
	init_completion(&v->latched);
	drm = &v->drm;
	ret = drmm_mode_config_init(drm);
	if (ret)
		return ret;
	drm->mode_config.funcs = &config_funcs;
	drm->mode_config.helper_private = &helpers;
	drm->mode_config.min_width = drm->mode_config.max_width = v->mode.hdisplay;
	drm->mode_config.min_height = drm->mode_config.max_height = v->mode.vdisplay;

	ret = drm_connector_init(drm, &v->connector, &connector_funcs, DRM_MODE_CONNECTOR_DSI);
	if (ret)
		return ret;
	drm_connector_helper_add(&v->connector, &connector_helpers);
	ret = drm_simple_display_pipe_init(drm, &v->pipe, &pipe_funcs, formats,
					   ARRAY_SIZE(formats), NULL, &v->connector);
	if (ret)
		return ret;
	ret = drm_vblank_init(drm, 1);
	if (ret)
		return ret;
	drm_mode_config_reset(drm);
#ifdef CONFIG_AW_DISP2_TSP_KMS_ROTATE
	if (v->rotate) {
		ret = tsp_rot_init(dev, &v->rot);
		if (ret)
			return ret;
	}
#endif
	ret = drm_dev_register(drm, 0);
	if (ret) {
#ifdef CONFIG_AW_DISP2_TSP_KMS_ROTATE
		if (v->rotate)
			tsp_rot_fini(dev, &v->rot);
#endif
		return ret;
	}
	display = v;
	dev_info(dev, "KMS %s @ %d Hz, panel %ux%u, %s\n", v->mode.name,
		 drm_mode_vrefresh(&v->mode), v->panel_width, v->panel_height,
		 v->rotate ? "G2D 270 degrees" : "direct scanout");
	return 0;
}

int a133_kms_suspend(void)
{
	return display ? drm_mode_config_helper_suspend(&display->drm) : 0;
}

int a133_kms_resume(void)
{
	return display ? drm_mode_config_helper_resume(&display->drm) : 0;
}

void a133_kms_exit(void)
{
	unsigned long flags;

	if (!display)
		return;
	drm_dev_unplug(&display->drm);
	drm_atomic_helper_shutdown(&display->drm);
	spin_lock_irqsave(&irq_lock, flags);
	active = NULL;
	display->pending = false;
	spin_unlock_irqrestore(&irq_lock, flags);
}

/* Even on a failed restore, disp_shutdown has now stopped the output. */
void a133_kms_release(void)
{
	if (!display)
		return;
	drm_framebuffer_assign(&display->front, NULL);
	drm_framebuffer_assign(&display->failed, NULL);
#ifdef CONFIG_AW_DISP2_TSP_KMS_ROTATE
	if (display->rotate)
		tsp_rot_fini(display->drm.dev, &display->rot);
#endif
	display = NULL;
}
