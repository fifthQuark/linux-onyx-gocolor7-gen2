// SPDX-License-Identifier: GPL-2.0-only
/*
 * Onyx Boox Go Color 7 Gen 2: DSI link to the e-ink timing controller.
 *
 * The "panel" on DSI0 is a Lattice MachXO3 FPGA (i2c 0x40, configured from its own NVCM)
 * that turns a 213x1699@90 RGB888 command-mode stream into the e-ink source/gate signals.
 * The panel's high voltages come from the FP9931 (separate regulator driver) and are NOT
 * touched here, so nothing this driver does can change the image on the panel.
 *
 * Bring-up stage 1: power the FPGA (vdd1v8, vdd3v, vdd1v2 = 1.15 V), keep its user logic
 * in reset (Onyx only releases it after the panel's V3P3 is on), bring up the DSI link and
 * send the stock init command. Writing 1 to the "fpga_run" sysfs attribute releases the
 * FPGA reset (for later stages; Onyx: mxo sleep/idle callbacks toggle the same line).
 *
 * Power order from the Onyx kernel (mxo_power_ctrl): rails on, reset asserted, vdd3v,
 * 1 ms, vdd1v2, 1 ms, INITN check (cycle vdd1v2 if it reads high), 3.2 ms, release reset.
 * PROGRAMN (program-enable) stays an input with pull-up (never drive it: low = reconfigure).
 *
 * Stage 2: panel power. "v3p3-supply" (FP9931 V3P3 switch: the panel's 3.3 V logic rail) goes
 * on with the FPGA, before its reset is released, and off after it is back in reset: the
 * panel's driver chips must be powered while the FPGA starts sending timing frames, otherwise
 * the following waveform has (almost) no effect (seen on the panel 2026-12-23).
 * "vcom-supply" (FP9931 EN + power-good: VPOS/VNEG/VCOM) is the high voltage, switched per
 * update through the "hv" sysfs attribute with two interlocks: the hv_allow module parameter
 * must be set, and the FPGA must be powered and running. HV switches itself off after
 * hv_max_ms (default 5 s) whatever userspace does, and on unprepare, fpga_run=0 and driver
 * removal. Down order as Onyx: EN off, 30 ms, V3P3 off.
 *
 * "onyx,video-mode" selects the stock video-mode panel config (porches 2) instead of
 * command mode, so frames go out every vblank at 90 Hz with the stock line rate.
 */
#include <linux/delay.h>
#include <linux/mutex.h>
#include <linux/workqueue.h>
#include <linux/gpio/consumer.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/regulator/consumer.h>

#include <video/mipi_display.h>

#include <drm/drm_mipi_dsi.h>
#include <drm/drm_modes.h>
#include <drm/drm_panel.h>

struct eink_tcon {
	struct drm_panel panel;
	struct mipi_dsi_device *dsi;
	struct regulator *vdd1v8, *vdd3v, *vdd1v2;
	struct gpio_desc *fpga_reset;	/* active low on the board, logical 1 = in reset */
	struct gpio_desc *dsi_reset;	/* stock "platform-reset-gpio" */
	struct gpio_desc *program;	/* PROGRAMN, input only */
	struct gpio_desc *initn, *done;	/* inputs */
	struct regulator *vcom, *v3p3;	/* optional: FP9931 EN/PG and V3P3 */
	struct mutex hv_lock;
	struct delayed_work hv_off_work;
	bool hv_on;
	bool v3p3_on;
	bool video;
	bool powered;
	bool run;
};

static bool hv_allow;
module_param(hv_allow, bool, 0644);
MODULE_PARM_DESC(hv_allow, "Allow the hv sysfs attribute to switch on panel high voltage");

static unsigned int hv_max_ms = 5000;
module_param(hv_max_ms, uint, 0644);
MODULE_PARM_DESC(hv_max_ms, "Panel high voltage auto-off time in ms (100..10000)");

static inline struct eink_tcon *to_tcon(struct drm_panel *p)
{
	return container_of(p, struct eink_tcon, panel);
}

static int gval(struct gpio_desc *g)
{
	return g ? gpiod_get_raw_value_cansleep(g) : -1;
}

static void tcon_log_state(struct eink_tcon *t, const char *when)
{
	dev_info(&t->dsi->dev, "%s: INITN %d DONE %d PROGRAMN %d reset %s\n", when,
		 gval(t->initn), gval(t->done), gval(t->program),
		 t->run ? "released" : "held");
}

/* caller holds hv_lock */
static void tcon_hv_off_locked(struct eink_tcon *t, const char *why)
{
	if (!t->hv_on)
		return;
	regulator_disable(t->vcom);	/* EN low: VCOM, VPOS, VNEG off */
	t->hv_on = false;
	dev_info(&t->dsi->dev, "panel HV off (%s)\n", why);
}

static void tcon_hv_off(struct eink_tcon *t, const char *why)
{
	cancel_delayed_work_sync(&t->hv_off_work);
	mutex_lock(&t->hv_lock);
	tcon_hv_off_locked(t, why);
	mutex_unlock(&t->hv_lock);
}

static void tcon_hv_timeout(struct work_struct *w)
{
	struct eink_tcon *t = container_of(to_delayed_work(w), struct eink_tcon, hv_off_work);

	mutex_lock(&t->hv_lock);
	if (t->hv_on)
		dev_warn(&t->dsi->dev, "panel HV auto-off after %u ms\n", hv_max_ms);
	tcon_hv_off_locked(t, "timeout");
	mutex_unlock(&t->hv_lock);
}

static int tcon_hv_on(struct eink_tcon *t)
{
	unsigned int ms = clamp(hv_max_ms, 100U, 10000U);
	int ret = 0;

	mutex_lock(&t->hv_lock);
	if (t->hv_on)
		goto out;
	if (!hv_allow || !t->vcom || !t->v3p3) {
		ret = -EPERM;
		goto out;
	}
	if (!t->powered || !t->run || !t->v3p3_on) {
		ret = -EBUSY;
		goto out;
	}
	ret = regulator_enable(t->vcom);	/* EN high, waits for power-good */
	if (ret) {
		dev_err(&t->dsi->dev, "panel HV: power-good failed (%d)\n", ret);
		goto out;
	}
	t->hv_on = true;
	schedule_delayed_work(&t->hv_off_work, msecs_to_jiffies(ms));
	dev_info(&t->dsi->dev, "panel HV on (auto-off in %u ms)\n", ms);
out:
	mutex_unlock(&t->hv_lock);
	return ret;
}

static int tcon_power_on(struct eink_tcon *t)
{
	int ret;

	if (t->powered)
		return 0;
	gpiod_set_value_cansleep(t->fpga_reset, 1);
	ret = regulator_enable(t->vdd1v8);
	if (ret)
		return ret;
	ret = regulator_enable(t->vdd3v);
	if (ret)
		goto off_1v8;
	usleep_range(1000, 1500);
	ret = regulator_enable(t->vdd1v2);
	if (ret)
		goto off_3v;
	usleep_range(1000, 1500);
	if (gval(t->initn) == 1) {
		/* Onyx: "error! before gpio_program_init value[1]" -> cycle the core rail */
		dev_warn(&t->dsi->dev, "INITN high after core power-up, cycling vdd1v2\n");
		regulator_disable(t->vdd1v2);
		usleep_range(5000, 6000);
		ret = regulator_enable(t->vdd1v2);
		if (ret)
			goto off_3v;
		usleep_range(2000, 2500);
	}
	usleep_range(3200, 4000);
	if (t->v3p3 && !t->v3p3_on) {
		/* Onyx releases the FPGA reset only after the panel's V3P3 is on */
		ret = regulator_enable(t->v3p3);
		if (ret)
			dev_err(&t->dsi->dev, "V3P3 on failed (%d): panel HV stays locked\n", ret);
		else
			t->v3p3_on = true;
		usleep_range(2000, 3000);
	}
	if (t->run) {
		gpiod_set_value_cansleep(t->fpga_reset, 0);
		usleep_range(3200, 4000);
	}
	t->powered = true;
	msleep(20);	/* NVCM configuration time; log what the FPGA reports */
	tcon_log_state(t, "power on");
	return 0;

off_3v:
	regulator_disable(t->vdd3v);
off_1v8:
	regulator_disable(t->vdd1v8);
	return ret;
}

static void tcon_power_off(struct eink_tcon *t)
{
	if (!t->powered)
		return;
	tcon_hv_off(t, "power off");
	gpiod_set_value_cansleep(t->fpga_reset, 1);
	usleep_range(1000, 1500);
	if (t->v3p3_on) {
		/*
		 * Let the FP9931 finish its EN power-down sequence first (stock waits 30 ms): after
		 * only 2 ms the chip set the V3P3 enable bit again behind the regmap cache.
		 */
		msleep(30);
		regulator_disable(t->v3p3);
		t->v3p3_on = false;
	}
	regulator_disable(t->vdd1v2);
	regulator_disable(t->vdd3v);
	regulator_disable(t->vdd1v8);
	t->powered = false;
}

static int tcon_prepare(struct drm_panel *panel)
{
	struct eink_tcon *t = to_tcon(panel);
	struct mipi_dsi_multi_context ctx = { .dsi = t->dsi };
	static const u8 pixfmt[] = { MIPI_DCS_SET_PIXEL_FORMAT, 0x07 };
	int ret;

	ret = tcon_power_on(t);
	if (ret)
		return ret;

	/* stock qcom,mdss-dsi-reset-sequence = <1 10 0 10 1 10> (raw levels) */
	if (t->dsi_reset) {
		gpiod_set_value_cansleep(t->dsi_reset, 0);
		usleep_range(10000, 11000);
		gpiod_set_value_cansleep(t->dsi_reset, 1);
		usleep_range(10000, 11000);
		gpiod_set_value_cansleep(t->dsi_reset, 0);
		usleep_range(10000, 11000);
	}

	/* stock on-command: 15 01 00 00 09 00 02 3A 07, sent in LP mode */
	t->dsi->mode_flags |= MIPI_DSI_MODE_LPM;
	mipi_dsi_dcs_write_buffer_multi(&ctx, pixfmt, sizeof(pixfmt));
	if (t->video)
		t->dsi->mode_flags &= ~MIPI_DSI_MODE_LPM;
	if (ctx.accum_err)
		dev_warn(&t->dsi->dev, "init command failed: %d (FPGA in reset?)\n", ctx.accum_err);
	/* An FPGA held in reset may not ACK; the link itself is what stage 1 tests. */
	return 0;
}

static int tcon_unprepare(struct drm_panel *panel)
{
	struct eink_tcon *t = to_tcon(panel);

	if (t->dsi_reset)
		gpiod_set_value_cansleep(t->dsi_reset, 1);
	tcon_power_off(t);
	return 0;
}

/* qcom,mdss-dsi-panel-width/height 213 x 1699, porches 1/1/1, 90 Hz */
static const struct drm_display_mode tcon_mode = {
	.clock = (213 + 1 + 1 + 1) * (1699 + 1 + 1 + 1) * 90 / 1000,
	.hdisplay = 213,
	.hsync_start = 213 + 1,
	.hsync_end = 213 + 1 + 1,
	.htotal = 213 + 1 + 1 + 1,
	.vdisplay = 1699,
	.vsync_start = 1699 + 1,
	.vsync_end = 1699 + 1 + 1,
	.vtotal = 1699 + 1 + 1 + 1,
	.width_mm = 107,
	.height_mm = 142,
};

/*
 * Stock "onyx video mode dsi epdc panel" (porches 2/2/2), but with the vertical back porch
 * widened to 57 lines (vtotal 1760): with only 4 blanking lines the DPU cannot prefetch and
 * the DSI video FIFO underflows continuously. 85 Hz = the waveform file's frame rate; the
 * line time (6.68 us) is within 2.4 % of stock's.
 */
static const struct drm_display_mode tcon_video_mode = {
	.clock = (213 + 2 + 2 + 2) * 1760 * 85 / 1000,
	.hdisplay = 213,
	.hsync_start = 213 + 2,
	.hsync_end = 213 + 2 + 2,
	.htotal = 213 + 2 + 2 + 2,
	.vdisplay = 1699,
	.vsync_start = 1699 + 2,
	.vsync_end = 1699 + 2 + 2,
	.vtotal = 1760,
	.width_mm = 107,
	.height_mm = 142,
};

static int tcon_get_modes(struct drm_panel *panel, struct drm_connector *connector)
{
	struct eink_tcon *t = to_tcon(panel);
	struct drm_display_mode *m = drm_mode_duplicate(connector->dev,
							t->video ? &tcon_video_mode : &tcon_mode);

	if (!m)
		return 0;
	drm_mode_set_name(m);
	m->type = DRM_MODE_TYPE_DRIVER | DRM_MODE_TYPE_PREFERRED;
	connector->display_info.width_mm = m->width_mm;
	connector->display_info.height_mm = m->height_mm;
	drm_mode_probed_add(connector, m);
	return 1;
}

static const struct drm_panel_funcs tcon_funcs = {
	.prepare = tcon_prepare,
	.unprepare = tcon_unprepare,
	.get_modes = tcon_get_modes,
};

static ssize_t fpga_state_show(struct device *dev, struct device_attribute *a, char *buf)
{
	struct eink_tcon *t = mipi_dsi_get_drvdata(to_mipi_dsi_device(dev));

	return sysfs_emit(buf, "powered %d run %d INITN %d DONE %d PROGRAMN %d\n",
			  t->powered, t->run, gval(t->initn), gval(t->done), gval(t->program));
}
static DEVICE_ATTR_RO(fpga_state);

static ssize_t fpga_run_store(struct device *dev, struct device_attribute *a,
			      const char *buf, size_t n)
{
	struct eink_tcon *t = mipi_dsi_get_drvdata(to_mipi_dsi_device(dev));
	bool v;
	int ret = kstrtobool(buf, &v);

	if (ret)
		return ret;
	if (!v)
		tcon_hv_off(t, "fpga_run=0");
	t->run = v;
	if (t->powered) {
		gpiod_set_value_cansleep(t->fpga_reset, !v);
		usleep_range(3200, 4000);
		tcon_log_state(t, v ? "reset released" : "reset asserted");
	}
	return n;
}

static ssize_t fpga_run_show(struct device *dev, struct device_attribute *a, char *buf)
{
	struct eink_tcon *t = mipi_dsi_get_drvdata(to_mipi_dsi_device(dev));

	return sysfs_emit(buf, "%d\n", t->run);
}
static DEVICE_ATTR_RW(fpga_run);

static ssize_t hv_store(struct device *dev, struct device_attribute *a,
			const char *buf, size_t n)
{
	struct eink_tcon *t = mipi_dsi_get_drvdata(to_mipi_dsi_device(dev));
	bool v;
	int ret = kstrtobool(buf, &v);

	if (ret)
		return ret;
	if (v)
		ret = tcon_hv_on(t);
	else
		tcon_hv_off(t, "sysfs");
	return ret ? ret : n;
}

static ssize_t hv_show(struct device *dev, struct device_attribute *a, char *buf)
{
	struct eink_tcon *t = mipi_dsi_get_drvdata(to_mipi_dsi_device(dev));

	return sysfs_emit(buf, "%d allow %d max_ms %u supplies %d\n", t->hv_on, hv_allow,
			  hv_max_ms, t->vcom && t->v3p3);
}
static DEVICE_ATTR_RW(hv);

static void tcon_hv_cleanup(void *data)
{
	tcon_hv_off(data, "remove");
}

static struct attribute *tcon_attrs[] = {
	&dev_attr_fpga_state.attr,
	&dev_attr_fpga_run.attr,
	&dev_attr_hv.attr,
	NULL
};
ATTRIBUTE_GROUPS(tcon);

static int tcon_probe(struct mipi_dsi_device *dsi)
{
	struct device *dev = &dsi->dev;
	struct eink_tcon *t;
	int ret;

	t = devm_drm_panel_alloc(dev, struct eink_tcon, panel, &tcon_funcs,
				 DRM_MODE_CONNECTOR_DSI);
	if (IS_ERR(t))
		return PTR_ERR(t);
	t->dsi = dsi;
	mipi_dsi_set_drvdata(dsi, t);

	t->vdd1v8 = devm_regulator_get(dev, "vdd1v8");
	if (IS_ERR(t->vdd1v8))
		return dev_err_probe(dev, PTR_ERR(t->vdd1v8), "vdd1v8\n");
	t->vdd3v = devm_regulator_get(dev, "vdd3v");
	if (IS_ERR(t->vdd3v))
		return dev_err_probe(dev, PTR_ERR(t->vdd3v), "vdd3v\n");
	t->vdd1v2 = devm_regulator_get(dev, "vdd1v2");
	if (IS_ERR(t->vdd1v2))
		return dev_err_probe(dev, PTR_ERR(t->vdd1v2), "vdd1v2\n");
	/* stock vdd1v2_uV = 1150000; L3E (nldo) steps 8 mV -> nearest step above is 1.152 V */
	ret = regulator_set_voltage(t->vdd1v2, 1150000, 1160000);
	if (ret)
		dev_warn(dev, "vdd1v2: cannot set 1.15-1.16 V (%d), using DT default\n", ret);
	ret = regulator_set_voltage(t->vdd3v, 3000000, 3000000);
	if (ret)
		dev_warn(dev, "vdd3v: cannot set 3.0 V (%d), using DT default\n", ret);

	mutex_init(&t->hv_lock);
	INIT_DELAYED_WORK(&t->hv_off_work, tcon_hv_timeout);
	t->video = of_property_read_bool(dev->of_node, "onyx,video-mode");
	t->vcom = devm_regulator_get_optional(dev, "vcom");
	if (IS_ERR(t->vcom)) {
		if (PTR_ERR(t->vcom) != -ENODEV)
			return dev_err_probe(dev, PTR_ERR(t->vcom), "vcom\n");
		t->vcom = NULL;
	}
	t->v3p3 = devm_regulator_get_optional(dev, "v3p3");
	if (IS_ERR(t->v3p3)) {
		if (PTR_ERR(t->v3p3) != -ENODEV)
			return dev_err_probe(dev, PTR_ERR(t->v3p3), "v3p3\n");
		t->v3p3 = NULL;
	}
	ret = devm_add_action_or_reset(dev, tcon_hv_cleanup, t);
	if (ret)
		return ret;

	t->fpga_reset = devm_gpiod_get(dev, "fpga-reset", GPIOD_OUT_HIGH); /* held in reset */
	if (IS_ERR(t->fpga_reset))
		return dev_err_probe(dev, PTR_ERR(t->fpga_reset), "fpga-reset gpio\n");
	t->dsi_reset = devm_gpiod_get_optional(dev, "reset", GPIOD_OUT_HIGH);
	if (IS_ERR(t->dsi_reset))
		return dev_err_probe(dev, PTR_ERR(t->dsi_reset), "reset gpio\n");
	t->program = devm_gpiod_get_optional(dev, "program", GPIOD_IN);
	if (IS_ERR(t->program))
		return dev_err_probe(dev, PTR_ERR(t->program), "program gpio\n");
	t->initn = devm_gpiod_get_optional(dev, "initn", GPIOD_IN);
	if (IS_ERR(t->initn))
		return dev_err_probe(dev, PTR_ERR(t->initn), "initn gpio\n");
	t->done = devm_gpiod_get_optional(dev, "done", GPIOD_IN);
	if (IS_ERR(t->done))
		return dev_err_probe(dev, PTR_ERR(t->done), "done gpio\n");

	t->panel.prepare_prev_first = true;
	ret = devm_drm_panel_add(dev, &t->panel);
	if (ret)
		return ret;

	dsi->lanes = 2;
	dsi->format = MIPI_DSI_FMT_RGB888;
	if (t->video)	/* stock: non_burst_sync_event, BLLP/EOF in LP */
		dsi->mode_flags = MIPI_DSI_MODE_VIDEO | MIPI_DSI_MODE_LPM;
	else
		dsi->mode_flags = MIPI_DSI_MODE_LPM | MIPI_DSI_CLOCK_NON_CONTINUOUS;
	dev_info(dev, "%s mode, HV supplies %s\n", t->video ? "video" : "command",
		 t->vcom && t->v3p3 ? "present" : "absent");
	ret = devm_mipi_dsi_attach(dev, dsi);
	if (ret)
		return dev_err_probe(dev, ret, "dsi attach\n");
	tcon_log_state(t, "probe");
	return 0;
}

static const struct of_device_id tcon_of_match[] = {
	{ .compatible = "onyx,gc7g2-eink-tcon" },
	{ }
};
MODULE_DEVICE_TABLE(of, tcon_of_match);

static struct mipi_dsi_driver tcon_driver = {
	.probe = tcon_probe,
	.driver = {
		.name = "panel-onyx-eink-tcon",
		.of_match_table = tcon_of_match,
		.dev_groups = tcon_groups,
	},
};
module_mipi_dsi_driver(tcon_driver);

MODULE_DESCRIPTION("Onyx GC7 Gen 2 e-ink TCON (MachXO3) DSI link");
MODULE_LICENSE("GPL");
