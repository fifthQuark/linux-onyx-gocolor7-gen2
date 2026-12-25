// SPDX-License-Identifier: GPL-2.0-only
/*
 * onyx-epd: the e-ink screen of the Onyx Boox Go Color 7 Gen 2 as a plain DRM/KMS display.
 *
 * The panel itself is driven by a user-space daemon (epdd) through the MSM DSI link: every
 * panel update is a waveform of raw frames that the e-ink timing controller expects, which is
 * nothing a normal KMS client can produce. This driver gives the rest of Linux an ordinary
 * screen instead: one 1264x1680 XRGB8888 CRTC/plane/connector (GEM shmem, fbdev emulation for
 * the console, damage clips). Every commit is copied into a shadow image that epdd maps from
 * /dev/onyx-epd; read()/poll() on that device report the merged damage rectangle, and epdd turns
 * it into a panel update (DU/GC16/...).
 *
 *   mmap(/dev/onyx-epd)  read-only, ONYX_EPD_STRIDE * ONYX_EPD_HEIGHT bytes, XRGB8888
 *   read(/dev/onyx-epd)  struct onyx_epd_damage (blocks until damage unless O_NONBLOCK);
 *                        the pending damage is cleared by the read
 *
 * A new open() starts with the whole screen pending, so a restarted daemon redraws everything.
 */
#include <linux/backlight.h>
#include <linux/device/faux.h>
#include <linux/fs.h>
#include <linux/miscdevice.h>
#include <linux/mm.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/poll.h>
#include <linux/spinlock.h>
#include <linux/uaccess.h>
#include <linux/vmalloc.h>
#include <linux/wait.h>

#include <drm/clients/drm_client_setup.h>
#include <drm/drm_atomic.h>
#include <drm/drm_atomic_helper.h>
#include <drm/drm_damage_helper.h>
#include <drm/drm_drv.h>
#include <drm/drm_modes.h>
#include <drm/drm_fbdev_shmem.h>
#include <drm/drm_format_helper.h>
#include <drm/drm_fourcc.h>
#include <drm/drm_framebuffer.h>
#include <drm/drm_gem_atomic_helper.h>
#include <drm/drm_gem_framebuffer_helper.h>
#include <drm/drm_gem_shmem_helper.h>
#include <drm/drm_managed.h>
#include <drm/drm_print.h>
#include <drm/drm_probe_helper.h>
#include <drm/drm_rect.h>

#define ONYX_EPD_WIDTH		1264
#define ONYX_EPD_HEIGHT		1680
#define ONYX_EPD_STRIDE		(ONYX_EPD_WIDTH * 4)
#define ONYX_EPD_SIZE		(ONYX_EPD_STRIDE * ONYX_EPD_HEIGHT)
/* 7.0" 3:4, 300 dpi */
#define ONYX_EPD_WIDTH_MM	107
#define ONYX_EPD_HEIGHT_MM	142

/* what read() returns; epdd has a copy of this layout */
struct onyx_epd_damage {
	__u32 seq;		/* commits copied so far */
	__u32 x, y, w, h;	/* merged damage since the last read (w = 0: none) */
	__u32 width, height, stride;
};

struct onyx_epd {
	struct drm_device drm;
	struct drm_plane plane;
	struct drm_crtc crtc;
	struct drm_encoder encoder;
	struct drm_connector connector;

	void *shadow;		/* vmalloc_user, ONYX_EPD_SIZE */
	spinlock_t lock;	/* damage and seq */
	struct drm_rect damage;	/* pending, empty when x1 >= x2 */
	u32 seq;
	wait_queue_head_t wq;
	struct miscdevice misc;
};

static struct faux_device *onyx_epd_fdev;

static struct onyx_epd *to_epd(struct drm_device *drm)
{
	return container_of(drm, struct onyx_epd, drm);
}

static void onyx_epd_add_damage(struct onyx_epd *epd, const struct drm_rect *r)
{
	unsigned long flags;

	spin_lock_irqsave(&epd->lock, flags);
	if (epd->damage.x1 >= epd->damage.x2) {
		epd->damage = *r;
	} else {
		epd->damage.x1 = min(epd->damage.x1, r->x1);
		epd->damage.y1 = min(epd->damage.y1, r->y1);
		epd->damage.x2 = max(epd->damage.x2, r->x2);
		epd->damage.y2 = max(epd->damage.y2, r->y2);
	}
	epd->seq++;
	spin_unlock_irqrestore(&epd->lock, flags);
	wake_up_interruptible(&epd->wq);
}

/* ---- /dev/onyx-epd */

static struct onyx_epd *misc_to_epd(struct file *f)
{
	return container_of(f->private_data, struct onyx_epd, misc);
}

static int onyx_epd_open(struct inode *inode, struct file *f)
{
	struct onyx_epd *epd = misc_to_epd(f);
	struct drm_rect all = DRM_RECT_INIT(0, 0, ONYX_EPD_WIDTH, ONYX_EPD_HEIGHT);

	if (f->f_mode & FMODE_WRITE)
		return -EPERM;
	onyx_epd_add_damage(epd, &all);
	return 0;
}

static bool onyx_epd_pending(struct onyx_epd *epd)
{
	unsigned long flags;
	bool p;

	spin_lock_irqsave(&epd->lock, flags);
	p = epd->damage.x1 < epd->damage.x2;
	spin_unlock_irqrestore(&epd->lock, flags);
	return p;
}

static ssize_t onyx_epd_read(struct file *f, char __user *buf, size_t len, loff_t *off)
{
	struct onyx_epd *epd = misc_to_epd(f);
	struct onyx_epd_damage d = {
		.width = ONYX_EPD_WIDTH, .height = ONYX_EPD_HEIGHT, .stride = ONYX_EPD_STRIDE,
	};
	unsigned long flags;
	int ret;

	if (len < sizeof(d))
		return -EINVAL;
	if (!(f->f_flags & O_NONBLOCK)) {
		ret = wait_event_interruptible(epd->wq, onyx_epd_pending(epd));
		if (ret)
			return ret;
	}
	spin_lock_irqsave(&epd->lock, flags);
	d.seq = epd->seq;
	if (epd->damage.x1 < epd->damage.x2) {
		d.x = epd->damage.x1;
		d.y = epd->damage.y1;
		d.w = drm_rect_width(&epd->damage);
		d.h = drm_rect_height(&epd->damage);
	}
	epd->damage = (struct drm_rect){ 0, 0, 0, 0 };
	spin_unlock_irqrestore(&epd->lock, flags);
	if (copy_to_user(buf, &d, sizeof(d)))
		return -EFAULT;
	return sizeof(d);
}

static __poll_t onyx_epd_poll(struct file *f, poll_table *wait)
{
	struct onyx_epd *epd = misc_to_epd(f);

	poll_wait(f, &epd->wq, wait);
	return onyx_epd_pending(epd) ? EPOLLIN | EPOLLRDNORM : 0;
}

static int onyx_epd_mmap(struct file *f, struct vm_area_struct *vma)
{
	struct onyx_epd *epd = misc_to_epd(f);

	if (vma->vm_flags & VM_WRITE)
		return -EPERM;
	vm_flags_clear(vma, VM_MAYWRITE);
	return remap_vmalloc_range(vma, epd->shadow, vma->vm_pgoff);
}

static const struct file_operations onyx_epd_misc_fops = {
	.owner = THIS_MODULE,
	.open = onyx_epd_open,
	.read = onyx_epd_read,
	.poll = onyx_epd_poll,
	.mmap = onyx_epd_mmap,
	.llseek = noop_llseek,
};

/* ---- KMS */

static const struct drm_display_mode onyx_epd_mode = {
	/* nominal 60 Hz; nothing is scanned out, the panel is refreshed per damage */
	DRM_SIMPLE_MODE(ONYX_EPD_WIDTH, ONYX_EPD_HEIGHT, ONYX_EPD_WIDTH_MM, ONYX_EPD_HEIGHT_MM),
};

static int onyx_epd_get_modes(struct drm_connector *connector)
{
	return drm_connector_helper_get_modes_fixed(connector, &onyx_epd_mode);
}

static int onyx_epd_plane_atomic_check(struct drm_plane *plane, struct drm_atomic_commit *state)
{
	struct drm_plane_state *new_plane_state = drm_atomic_get_new_plane_state(state, plane);
	struct drm_crtc_state *new_crtc_state = NULL;

	if (new_plane_state->crtc)
		new_crtc_state = drm_atomic_get_new_crtc_state(state, new_plane_state->crtc);
	return drm_atomic_helper_check_plane_state(new_plane_state, new_crtc_state,
						   DRM_PLANE_NO_SCALING, DRM_PLANE_NO_SCALING,
						   false, false);
}

static void onyx_epd_plane_atomic_update(struct drm_plane *plane, struct drm_atomic_commit *state)
{
	struct drm_plane_state *old_state = drm_atomic_get_old_plane_state(state, plane);
	struct drm_plane_state *plane_state = plane->state;
	struct drm_shadow_plane_state *shadow = to_drm_shadow_plane_state(plane_state);
	struct onyx_epd *epd = to_epd(plane->dev);
	struct drm_framebuffer *fb = plane_state->fb;
	unsigned int pitch = ONYX_EPD_STRIDE;
	struct iosys_map dst;
	struct drm_rect clip;
	int idx;

	if (!fb || !plane_state->visible || !plane_state->crtc || !plane_state->crtc->state->active)
		return;
	if (!drm_atomic_helper_damage_merged(old_state, plane_state, &clip))
		return;
	if (!drm_dev_enter(&epd->drm, &idx))
		return;
	if (!drm_gem_fb_begin_cpu_access(fb, DMA_FROM_DEVICE)) {
		/* the plane covers the whole screen (no scaling, fixed mode) */
		iosys_map_set_vaddr(&dst, epd->shadow + clip.y1 * ONYX_EPD_STRIDE + clip.x1 * 4);
		drm_fb_memcpy(&dst, &pitch, shadow->data, fb, &clip);
		drm_gem_fb_end_cpu_access(fb, DMA_FROM_DEVICE);
		onyx_epd_add_damage(epd, &clip);
	}
	drm_dev_exit(idx);
}

static const struct drm_plane_helper_funcs onyx_epd_plane_helper_funcs = {
	DRM_GEM_SHADOW_PLANE_HELPER_FUNCS,
	.atomic_check = onyx_epd_plane_atomic_check,
	.atomic_update = onyx_epd_plane_atomic_update,
};

static const struct drm_plane_funcs onyx_epd_plane_funcs = {
	.update_plane = drm_atomic_helper_update_plane,
	.disable_plane = drm_atomic_helper_disable_plane,
	.destroy = drm_plane_cleanup,
	DRM_GEM_SHADOW_PLANE_FUNCS,
};

static int onyx_epd_crtc_atomic_check(struct drm_crtc *crtc, struct drm_atomic_commit *state)
{
	struct drm_crtc_state *crtc_state = drm_atomic_get_new_crtc_state(state, crtc);

	if (!crtc_state->enable)
		return 0;
	return drm_atomic_helper_check_crtc_primary_plane(crtc_state);
}

static enum drm_mode_status onyx_epd_mode_valid(struct drm_crtc *crtc,
						const struct drm_display_mode *mode)
{
	return mode->hdisplay == ONYX_EPD_WIDTH && mode->vdisplay == ONYX_EPD_HEIGHT ?
	       MODE_OK : MODE_BAD;
}

/*
 * The frontlight (lm3630a "frontlight" backlight) follows the screen: when the compositor
 * blanks the output (DPMS off, idle), the light goes off and comes back on unblank. Looked up
 * by name on every change, so the order of driver probing does not matter.
 */
static void onyx_epd_frontlight(bool on)
{
	struct backlight_device *bl = backlight_device_get_by_name("frontlight");

	if (!bl)
		return;
	if (on)
		backlight_enable(bl);
	else
		backlight_disable(bl);
	put_device(&bl->dev);
}

static void onyx_epd_crtc_atomic_enable(struct drm_crtc *crtc, struct drm_atomic_commit *state)
{
	onyx_epd_frontlight(true);
}

static void onyx_epd_crtc_atomic_disable(struct drm_crtc *crtc, struct drm_atomic_commit *state)
{
	onyx_epd_frontlight(false);
}

static const struct drm_crtc_helper_funcs onyx_epd_crtc_helper_funcs = {
	.mode_valid = onyx_epd_mode_valid,
	.atomic_check = onyx_epd_crtc_atomic_check,
	.atomic_enable = onyx_epd_crtc_atomic_enable,
	.atomic_disable = onyx_epd_crtc_atomic_disable,
};

static const struct drm_crtc_funcs onyx_epd_crtc_funcs = {
	.atomic_create_state = drm_atomic_helper_crtc_create_state,
	.set_config = drm_atomic_helper_set_config,
	.page_flip = drm_atomic_helper_page_flip,
	.destroy = drm_crtc_cleanup,
	.atomic_duplicate_state = drm_atomic_helper_crtc_duplicate_state,
	.atomic_destroy_state = drm_atomic_helper_crtc_destroy_state,
};

static const struct drm_encoder_funcs onyx_epd_encoder_funcs = {
	.destroy = drm_encoder_cleanup,
};

static const struct drm_connector_helper_funcs onyx_epd_connector_helper_funcs = {
	.get_modes = onyx_epd_get_modes,
};

static const struct drm_connector_funcs onyx_epd_connector_funcs = {
	.reset = drm_atomic_helper_connector_reset,
	.fill_modes = drm_helper_probe_single_connector_modes,
	.destroy = drm_connector_cleanup,
	.atomic_duplicate_state = drm_atomic_helper_connector_duplicate_state,
	.atomic_destroy_state = drm_atomic_helper_connector_destroy_state,
};

static const struct drm_mode_config_funcs onyx_epd_mode_config_funcs = {
	.fb_create = drm_gem_fb_create_with_dirty,
	.atomic_check = drm_atomic_helper_check,
	.atomic_commit = drm_atomic_helper_commit,
};

DEFINE_DRM_GEM_FOPS(onyx_epd_fops);

static const struct drm_driver onyx_epd_driver = {
	.driver_features = DRIVER_GEM | DRIVER_MODESET | DRIVER_ATOMIC,
	.fops = &onyx_epd_fops,
	.name = "onyx-epd",
	.desc = "Onyx Boox e-ink screen (shadow for the panel daemon)",
	.major = 1,
	.minor = 0,
	DRM_GEM_SHMEM_DRIVER_OPS,
	DRM_FBDEV_SHMEM_DRIVER_OPS,
};

static const u32 onyx_epd_formats[] = { DRM_FORMAT_XRGB8888 };

static int onyx_epd_create(struct device *dev)
{
	struct onyx_epd *epd;
	struct drm_device *drm;
	int ret;

	epd = devm_drm_dev_alloc(dev, &onyx_epd_driver, struct onyx_epd, drm);
	if (IS_ERR(epd))
		return PTR_ERR(epd);
	drm = &epd->drm;
	ret = dma_coerce_mask_and_coherent(dev, DMA_BIT_MASK(64));
	if (ret)
		return ret;

	epd->shadow = vmalloc_user(ONYX_EPD_SIZE);
	if (!epd->shadow)
		return -ENOMEM;
	memset(epd->shadow, 0xff, ONYX_EPD_SIZE);	/* white until the first commit */
	spin_lock_init(&epd->lock);
	init_waitqueue_head(&epd->wq);

	ret = drmm_mode_config_init(drm);
	if (ret)
		goto err_free;
	drm->mode_config.funcs = &onyx_epd_mode_config_funcs;
	drm->mode_config.min_width = ONYX_EPD_WIDTH;
	drm->mode_config.max_width = ONYX_EPD_WIDTH;
	drm->mode_config.min_height = ONYX_EPD_HEIGHT;
	drm->mode_config.max_height = ONYX_EPD_HEIGHT;
	drm->mode_config.preferred_depth = 24;

	ret = drm_universal_plane_init(drm, &epd->plane, 1, &onyx_epd_plane_funcs,
				       onyx_epd_formats, ARRAY_SIZE(onyx_epd_formats), NULL,
				       DRM_PLANE_TYPE_PRIMARY, NULL);
	if (ret)
		goto err_free;
	drm_plane_helper_add(&epd->plane, &onyx_epd_plane_helper_funcs);
	drm_plane_enable_fb_damage_clips(&epd->plane);

	ret = drm_crtc_init_with_planes(drm, &epd->crtc, &epd->plane, NULL,
					&onyx_epd_crtc_funcs, NULL);
	if (ret)
		goto err_free;
	drm_crtc_helper_add(&epd->crtc, &onyx_epd_crtc_helper_funcs);

	ret = drm_encoder_init(drm, &epd->encoder, &onyx_epd_encoder_funcs,
			       DRM_MODE_ENCODER_NONE, NULL);
	if (ret)
		goto err_free;
	epd->encoder.possible_crtcs = drm_crtc_mask(&epd->crtc);

	ret = drm_connector_init(drm, &epd->connector, &onyx_epd_connector_funcs,
				 DRM_MODE_CONNECTOR_DSI);
	if (ret)
		goto err_free;
	drm_connector_helper_add(&epd->connector, &onyx_epd_connector_helper_funcs);
	drm_connector_attach_encoder(&epd->connector, &epd->encoder);
	drm_mode_config_reset(drm);

	epd->misc.minor = MISC_DYNAMIC_MINOR;
	epd->misc.name = "onyx-epd";
	epd->misc.fops = &onyx_epd_misc_fops;
	epd->misc.mode = 0444;
	ret = misc_register(&epd->misc);
	if (ret)
		goto err_free;

	ret = drm_dev_register(drm, 0);
	if (ret)
		goto err_misc;
	drm_client_setup(drm, NULL);
	drm_info(drm, "e-ink shadow screen %dx%d, damage on /dev/onyx-epd\n",
		 ONYX_EPD_WIDTH, ONYX_EPD_HEIGHT);
	return 0;

err_misc:
	misc_deregister(&epd->misc);
err_free:
	vfree(epd->shadow);
	return ret;
}

static int __init onyx_epd_init(void)
{
	int ret;

	if (!of_machine_is_compatible("onyx,gocolor7-gen2"))
		return -ENODEV;
	onyx_epd_fdev = faux_device_create("onyx-epd", NULL, NULL);
	if (!onyx_epd_fdev)
		return -ENODEV;
	ret = onyx_epd_create(&onyx_epd_fdev->dev);
	if (ret) {
		faux_device_destroy(onyx_epd_fdev);
		onyx_epd_fdev = NULL;
	}
	return ret;
}
/* built in only: the shadow and the misc device live as long as the system */
device_initcall(onyx_epd_init);

MODULE_DESCRIPTION("Onyx Boox e-ink screen as a DRM display (shadow for the panel daemon)");
MODULE_LICENSE("GPL");
