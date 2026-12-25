// SPDX-License-Identifier: GPL-2.0-only
/*
 * Minimal PM7250B (SMB5-class) charger / battery reporting for the Boox Go Color 7 Gen 2.
 *
 * Mainline has no SMB5 charger or QG fuel-gauge driver. The PMIC charges on its own with
 * the limits the bootloader programmed; this driver:
 *   - reports USB online (USBIN ADC), charge status/type (CHGR BATTERY_CHARGER_STATUS_1),
 *     battery voltage (VBAT_SNS ADC), temperature (BAT_THERM ADC, optional) and an
 *     OCV-table capacity estimate from the monitored-battery node;
 *   - only ever LOWERS the float voltage / fast-charge current to the battery's
 *     constant-charge-*-max values (never raises them), so a wrong assumption about the
 *     register scaling can only reduce charging, not overcharge.
 *
 * Register layout from the downstream SMB5 driver (smb5-reg.h); peripheral subtypes
 * verified on the device (CHGR 0x80 @0x1000, USBIN 0x83 @0x1300).
 *
 * Fuel gauge (v10): the PM7250B QG peripheral (stock DT: qcom,qgauge@4800) measures the battery
 * current in hardware. Only its read-only result registers are used (qg-reg.h downstream):
 * LAST_BURST_AVG_I (held with DATA_CTL2 bit 0 while reading), scaled by the IBAT ADC range in the
 * subtype. Capacity is coulomb-counted from that current, started from the IR-compensated OCV,
 * set to 100 % at charge termination and re-anchored to the OCV after a long rest (suspend).
 * Without a working QG the old voltage-only estimate is used.
 */
#include <linux/delay.h>
#include <linux/iio/consumer.h>
#include <linux/math64.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/platform_device.h>
#include <linux/power_supply.h>
#include <linux/regmap.h>
#include <linux/timekeeping.h>
#include <linux/workqueue.h>

#define CHGR_STATUS_1		0x06
#define  CHGR_STATE_MASK	GENMASK(2, 0)
#define CHGR_FCC_CFG		0x61	/* 50 mA / LSB */
#define CHGR_FV_CFG		0x70	/* 3.6 V + 10 mV / LSB */
#define PERIPH_SUBTYPE		0x05

#define FCC_STEP_UA		50000
#define FV_MIN_UV		3600000
#define FV_STEP_UV		10000

#define POLL_MS			5000
#define QG_BASE			0x4800
#define  QG_SUBTYPE		0x05
#define   QG_ADC_IBAT_5A	0x3
#define  QG_STATUS1		0x08
#define   QG_OK			BIT(7)
#define  QG_DATA_CTL2		0x42
#define   QG_BURST_HOLD		BIT(0)
#define  QG_LAST_BURST_AVG_I	0xc6
#define RBAT_MOHM		150	/* cell + path resistance for the OCV estimate */
#define REST_ANCHOR_S		1800	/* re-anchor to OCV after sleeping this long */
#define USBIN_ONLINE_UV		4000000

enum smb5_state {
	SMB5_INHIBIT, SMB5_TRICKLE, SMB5_PRE, SMB5_FULLON,
	SMB5_TAPER, SMB5_TERMINATE, SMB5_PAUSE, SMB5_DISABLE,
};

static bool limit_writes = true;
module_param(limit_writes, bool, 0444);
MODULE_PARM_DESC(limit_writes, "lower FV/FCC to the battery's limits if they are higher");

struct chg {
	struct device *dev;
	struct regmap *map;
	u32 base;
	struct iio_channel *vbat, *usbin_v, *therm;
	struct power_supply *usb, *bat;
	struct power_supply_battery_info *info;
	struct delayed_work work;
	struct mutex lock;
	/* cached state */
	int online, state, status, capacity, fv_uv, fcc_ua;
	/* fuel gauge */
	bool qg;			/* QG current readable */
	int i_lsb_na;			/* nA per LSB of the IBAT ADC */
	int i_sign;			/* +1/-1: makes charging positive */
	int ibat_ua;			/* last current, + = charging */
	s64 charge_uah;			/* coulomb counter, -1 = not started */
	int full_uah;
	u64 last_ns;			/* CLOCK_BOOTTIME of the last integration */
};

static int rd(struct chg *c, u8 off, unsigned int *v)
{
	return regmap_read(c->map, c->base + off, v);
}

static int read_uv(struct iio_channel *ch, int *uv)
{
	if (!ch)
		return -ENODATA;
	return iio_read_channel_processed(ch, uv);
}

static int bat_temp_dc(struct chg *c, int *dc)
{
	int mc, ret = read_uv(c->therm, &mc);	/* milli-degC */

	if (!ret)
		*dc = mc / 100;
	return ret;
}

/* QG burst-average battery current (uA, positive = charging) */
static int qg_ibat(struct chg *c, int *ua)
{
	u8 b[2];
	s64 raw;
	int ret;

	ret = regmap_update_bits(c->map, QG_BASE + QG_DATA_CTL2, QG_BURST_HOLD, QG_BURST_HOLD);
	if (ret)
		return ret;
	ret = regmap_bulk_read(c->map, QG_BASE + QG_LAST_BURST_AVG_I, b, 2);
	regmap_update_bits(c->map, QG_BASE + QG_DATA_CTL2, QG_BURST_HOLD, 0);
	if (ret)
		return ret;
	raw = sign_extend32(b[0] | (b[1] << 8), 15);
	*ua = (int)div_s64(raw * c->i_lsb_na, 1000) * c->i_sign;
	return 0;
}

static int status_of(int online, int state)
{
	if (!online)
		return POWER_SUPPLY_STATUS_DISCHARGING;
	switch (state) {
	case SMB5_TRICKLE: case SMB5_PRE: case SMB5_FULLON: case SMB5_TAPER:
		return POWER_SUPPLY_STATUS_CHARGING;
	case SMB5_TERMINATE: case SMB5_INHIBIT:	/* inhibit: above recharge threshold */
		return POWER_SUPPLY_STATUS_FULL;
	default:
		return POWER_SUPPLY_STATUS_NOT_CHARGING;
	}
}

static int charge_type_of(int online, int state)
{
	if (!online)
		return POWER_SUPPLY_CHARGE_TYPE_NONE;
	switch (state) {
	case SMB5_TRICKLE: case SMB5_PRE: return POWER_SUPPLY_CHARGE_TYPE_TRICKLE;
	case SMB5_FULLON: return POWER_SUPPLY_CHARGE_TYPE_FAST;
	case SMB5_TAPER: return POWER_SUPPLY_CHARGE_TYPE_STANDARD;
	default: return POWER_SUPPLY_CHARGE_TYPE_NONE;
	}
}

/* OCV estimate from loaded VBAT; monotonic while (dis)charging to hide load steps. */
static void update_capacity(struct chg *c, int vbat_uv)
{
	int t_dc = 250, cap;

	if (!c->info || !c->info->ocv_table_size[0])
		return;
	bat_temp_dc(c, &t_dc);
	cap = power_supply_batinfo_ocv2cap(c->info, vbat_uv, t_dc / 10);
	if (cap < 0)
		return;
	if (c->status == POWER_SUPPLY_STATUS_FULL)
		cap = 100;
	if (c->capacity >= 0) {
		if (c->status == POWER_SUPPLY_STATUS_CHARGING && cap < c->capacity)
			cap = c->capacity;
		if (c->status == POWER_SUPPLY_STATUS_DISCHARGING && cap > c->capacity)
			cap = c->capacity;
	}
	c->capacity = clamp(cap, 0, 100);
}

static int ocv_capacity(struct chg *c, int vbat_uv, int ibat_ua)
{
	int t_dc = 250;

	if (!c->info || !c->info->ocv_table_size[0])
		return -ENODATA;
	bat_temp_dc(c, &t_dc);
	/* OCV = loaded voltage + I*R while discharging (ibat < 0), - I*R while charging */
	return power_supply_batinfo_ocv2cap(c->info, vbat_uv - ibat_ua / 1000 * RBAT_MOHM,
					    t_dc / 10);
}

/* coulomb counter; called with c->lock held */
static void update_gauge(struct chg *c, int vbat_uv)
{
	u64 now_ns = ktime_get_boottime_ns();
	s64 dt_ms = c->last_ns ? div_u64(now_ns - c->last_ns, NSEC_PER_MSEC) : 0;
	int ua, cap;

	if (qg_ibat(c, &ua)) {
		update_capacity(c, vbat_uv);
		return;
	}
	/* sign self-check: the charger says fast-charging, so the current must be positive */
	if (c->state == SMB5_FULLON && c->online > 0 && ua < -200000) {
		c->i_sign = -c->i_sign;
		ua = -ua;
		dev_info(c->dev, "QG current sign flipped (fast charge read %d uA)\n", -ua);
	}
	c->ibat_ua = ua;
	c->last_ns = now_ns;

	if (c->charge_uah < 0 || dt_ms > REST_ANCHOR_S * 1000LL) {
		/* start, or after a long rest (suspend): the voltage is close to the OCV */
		cap = ocv_capacity(c, vbat_uv, ua);
		if (cap < 0)
			return;
		if (c->charge_uah >= 0)
			dev_info(c->dev, "rested %lld s: re-anchored %d%% -> %d%%\n",
				 dt_ms / 1000, c->capacity, cap);
		c->charge_uah = (s64)c->full_uah * cap / 100;
	} else if (dt_ms <= 60000) {
		/* integrate (longer gaps = a short suspend: no current reading for it) */
		c->charge_uah += div_s64((s64)ua * dt_ms, 3600000);
	}
	if (c->status == POWER_SUPPLY_STATUS_FULL)
		c->charge_uah = c->full_uah;
	c->charge_uah = clamp_t(s64, c->charge_uah, 0, c->full_uah);
	cap = (int)div_s64(c->charge_uah * 100 + c->full_uah / 2, c->full_uah);
	/* never show 100 % while still charging, nor 0 % while the cell is clearly above empty */
	if (c->status == POWER_SUPPLY_STATUS_CHARGING && cap > 99)
		cap = 99;
	if (cap == 0 && vbat_uv > 3500000)
		cap = 1;
	c->capacity = cap;
}

static void poll(struct chg *c)
{
	unsigned int st = 0;
	int usb_uv = 0, vbat_uv = 0, online, state, status;
	bool changed;

	read_uv(c->usbin_v, &usb_uv);
	online = usb_uv > USBIN_ONLINE_UV;
	if (rd(c, CHGR_STATUS_1, &st))
		st = SMB5_DISABLE;
	state = st & CHGR_STATE_MASK;
	status = status_of(online, state);

	mutex_lock(&c->lock);
	changed = online != c->online || status != c->status;
	if (changed)
		dev_dbg(c->dev, "usbin %d uV, state %d -> status %d\n", usb_uv, state, status);
	c->online = online;
	c->state = state;
	c->status = status;
	if (!read_uv(c->vbat, &vbat_uv)) {
		int old = c->capacity;

		if (c->qg)
			update_gauge(c, vbat_uv);
		else
			update_capacity(c, vbat_uv);
		changed |= old != c->capacity;
	}
	mutex_unlock(&c->lock);

	if (changed) {
		power_supply_changed(c->bat);
		power_supply_changed(c->usb);
	}
}

static void poll_work(struct work_struct *w)
{
	struct chg *c = container_of(to_delayed_work(w), struct chg, work);

	poll(c);
	schedule_delayed_work(&c->work, msecs_to_jiffies(POLL_MS));
}

static void read_limits(struct chg *c)
{
	unsigned int v;

	if (!rd(c, CHGR_FV_CFG, &v))
		c->fv_uv = FV_MIN_UV + v * FV_STEP_UV;
	if (!rd(c, CHGR_FCC_CFG, &v))
		c->fcc_ua = v * FCC_STEP_UA;
}

static void apply_limits(struct chg *c)
{
	struct power_supply_battery_info *i = c->info;
	unsigned int fv, fcc;

	read_limits(c);
	dev_info(c->dev, "bootloader limits: FV %d uV, FCC %d uA\n", c->fv_uv, c->fcc_ua);
	if (!limit_writes || !i)
		return;
	if (i->constant_charge_voltage_max_uv > FV_MIN_UV &&
	    c->fv_uv > i->constant_charge_voltage_max_uv) {
		fv = (i->constant_charge_voltage_max_uv - FV_MIN_UV) / FV_STEP_UV;
		regmap_write(c->map, c->base + CHGR_FV_CFG, fv);
	}
	if (i->constant_charge_current_max_ua > 0 &&
	    c->fcc_ua > i->constant_charge_current_max_ua) {
		fcc = i->constant_charge_current_max_ua / FCC_STEP_UA;
		regmap_write(c->map, c->base + CHGR_FCC_CFG, fcc);
	}
	read_limits(c);
	dev_info(c->dev, "limits now: FV %d uV, FCC %d uA\n", c->fv_uv, c->fcc_ua);
}

static const enum power_supply_property bat_props[] = {
	POWER_SUPPLY_PROP_STATUS,
	POWER_SUPPLY_PROP_CHARGE_TYPE,
	POWER_SUPPLY_PROP_HEALTH,
	POWER_SUPPLY_PROP_PRESENT,
	POWER_SUPPLY_PROP_TECHNOLOGY,
	POWER_SUPPLY_PROP_VOLTAGE_NOW,
	POWER_SUPPLY_PROP_CAPACITY,
	POWER_SUPPLY_PROP_TEMP,
	POWER_SUPPLY_PROP_CHARGE_FULL_DESIGN,
	POWER_SUPPLY_PROP_CHARGE_FULL,
	POWER_SUPPLY_PROP_CHARGE_NOW,
	POWER_SUPPLY_PROP_CURRENT_NOW,
	POWER_SUPPLY_PROP_CONSTANT_CHARGE_VOLTAGE,
	POWER_SUPPLY_PROP_CONSTANT_CHARGE_CURRENT,
	POWER_SUPPLY_PROP_SCOPE,
};

static int bat_get(struct power_supply *psy, enum power_supply_property p,
		   union power_supply_propval *val)
{
	struct chg *c = power_supply_get_drvdata(psy);
	int ret = 0, t;

	mutex_lock(&c->lock);
	switch (p) {
	case POWER_SUPPLY_PROP_STATUS: val->intval = c->status; break;
	case POWER_SUPPLY_PROP_CHARGE_TYPE: val->intval = charge_type_of(c->online, c->state); break;
	case POWER_SUPPLY_PROP_HEALTH:
		val->intval = POWER_SUPPLY_HEALTH_GOOD;
		if (!bat_temp_dc(c, &t)) {
			if (t >= 600)
				val->intval = POWER_SUPPLY_HEALTH_OVERHEAT;
			else if (t <= 0)
				val->intval = POWER_SUPPLY_HEALTH_COLD;
		}
		break;
	case POWER_SUPPLY_PROP_PRESENT: val->intval = 1; break;
	case POWER_SUPPLY_PROP_TECHNOLOGY: val->intval = POWER_SUPPLY_TECHNOLOGY_LIPO; break;
	case POWER_SUPPLY_PROP_VOLTAGE_NOW: ret = read_uv(c->vbat, &val->intval); break;
	case POWER_SUPPLY_PROP_CAPACITY:
		if (c->capacity < 0)
			ret = -ENODATA;
		else
			val->intval = c->capacity;
		break;
	case POWER_SUPPLY_PROP_TEMP: ret = bat_temp_dc(c, &val->intval); break;
	case POWER_SUPPLY_PROP_CHARGE_FULL_DESIGN:
		if (c->info && c->info->charge_full_design_uah > 0)
			val->intval = c->info->charge_full_design_uah;
		else
			ret = -ENODATA;
		break;
	case POWER_SUPPLY_PROP_CHARGE_FULL:
		if (!c->qg || !c->full_uah)
			ret = -ENODATA;
		else
			val->intval = c->full_uah;
		break;
	case POWER_SUPPLY_PROP_CHARGE_NOW:
		if (!c->qg || c->charge_uah < 0)
			ret = -ENODATA;
		else
			val->intval = (int)c->charge_uah;
		break;
	case POWER_SUPPLY_PROP_CURRENT_NOW:
		/* fresh reading: + charging, - discharging (sysfs-class-power) */
		if (!c->qg || qg_ibat(c, &val->intval))
			ret = -ENODATA;
		break;
	case POWER_SUPPLY_PROP_CONSTANT_CHARGE_VOLTAGE: val->intval = c->fv_uv; break;
	case POWER_SUPPLY_PROP_CONSTANT_CHARGE_CURRENT: val->intval = c->fcc_ua; break;
	case POWER_SUPPLY_PROP_SCOPE: val->intval = POWER_SUPPLY_SCOPE_SYSTEM; break;
	default: ret = -EINVAL;
	}
	mutex_unlock(&c->lock);
	return ret;
}

static const enum power_supply_property usb_props[] = {
	POWER_SUPPLY_PROP_ONLINE,
	POWER_SUPPLY_PROP_VOLTAGE_NOW,
};

static int usb_get(struct power_supply *psy, enum power_supply_property p,
		   union power_supply_propval *val)
{
	struct chg *c = power_supply_get_drvdata(psy);

	switch (p) {
	case POWER_SUPPLY_PROP_ONLINE: val->intval = c->online; return 0;
	case POWER_SUPPLY_PROP_VOLTAGE_NOW: return read_uv(c->usbin_v, &val->intval);
	default: return -EINVAL;
	}
}

static const struct power_supply_desc bat_desc = {
	.name = "battery",
	.type = POWER_SUPPLY_TYPE_BATTERY,
	.properties = bat_props,
	.num_properties = ARRAY_SIZE(bat_props),
	.get_property = bat_get,
};

static const struct power_supply_desc usb_desc = {
	.name = "pm7250b-usb",
	.type = POWER_SUPPLY_TYPE_USB,
	.properties = usb_props,
	.num_properties = ARRAY_SIZE(usb_props),
	.get_property = usb_get,
};

static void stop_work(void *data)
{
	cancel_delayed_work_sync(data);
}

static int chg_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct power_supply_config cfg = {};
	unsigned int sub;
	struct chg *c;
	int ret;

	c = devm_kzalloc(dev, sizeof(*c), GFP_KERNEL);
	if (!c)
		return -ENOMEM;
	c->dev = dev;
	c->capacity = -1;
	c->online = -1;
	c->status = -1;
	mutex_init(&c->lock);
	c->map = dev_get_regmap(dev->parent, NULL);
	if (!c->map)
		return dev_err_probe(dev, -ENODEV, "no parent regmap\n");
	ret = device_property_read_u32(dev, "reg", &c->base);
	if (ret)
		return dev_err_probe(dev, ret, "no reg\n");
	ret = rd(c, PERIPH_SUBTYPE, &sub);
	if (ret || sub != 0x80)
		return dev_err_probe(dev, -ENODEV, "not an SMB5 CHGR peripheral (subtype 0x%x, %d)\n", sub, ret);

	c->vbat = devm_iio_channel_get(dev, "vbat");
	if (IS_ERR(c->vbat))
		return dev_err_probe(dev, PTR_ERR(c->vbat), "vbat channel\n");
	c->usbin_v = devm_iio_channel_get(dev, "usbin_v");
	if (IS_ERR(c->usbin_v))
		return dev_err_probe(dev, PTR_ERR(c->usbin_v), "usbin_v channel\n");
	c->therm = devm_iio_channel_get(dev, "bat_therm");
	if (IS_ERR(c->therm)) {
		if (PTR_ERR(c->therm) == -EPROBE_DEFER)
			return -EPROBE_DEFER;
		c->therm = NULL;
	}

	cfg.drv_data = c;
	cfg.fwnode = dev_fwnode(dev);
	c->bat = devm_power_supply_register(dev, &bat_desc, &cfg);
	if (IS_ERR(c->bat))
		return dev_err_probe(dev, PTR_ERR(c->bat), "register battery\n");
	cfg.fwnode = NULL;
	c->usb = devm_power_supply_register(dev, &usb_desc, &cfg);
	if (IS_ERR(c->usb))
		return dev_err_probe(dev, PTR_ERR(c->usb), "register usb\n");

	ret = power_supply_get_battery_info(c->bat, &c->info);
	if (ret) {
		dev_warn(dev, "no monitored-battery (%d): no capacity, limits untouched\n", ret);
		c->info = NULL;
	}
	apply_limits(c);

	/* fuel gauge: QG peripheral present and its FSM running? (read-only use) */
	c->charge_uah = -1;
	c->i_sign = -1;		/* Qualcomm QG: positive raw = discharge */
	if (c->info && c->info->charge_full_design_uah > 0 &&
	    !regmap_read(c->map, QG_BASE + 0x04, &sub) && sub == 0x0d &&	/* QG_TYPE */
	    !regmap_read(c->map, QG_BASE + PERIPH_SUBTYPE, &sub) &&
	    (sub == QG_ADC_IBAT_5A || sub == 0x4)) {
		unsigned int st = 0;

		c->i_lsb_na = sub == QG_ADC_IBAT_5A ? 152588 : 305176;
		c->full_uah = c->info->charge_full_design_uah;
		regmap_read(c->map, QG_BASE + QG_STATUS1, &st);
		c->qg = !qg_ibat(c, &c->ibat_ua);
		dev_info(dev, "QG subtype 0x%x status1 0x%x: %s, ibat %d uA\n", sub, st,
			 c->qg ? "coulomb counting" : "unreadable, voltage estimate", c->ibat_ua);
	}

	INIT_DELAYED_WORK(&c->work, poll_work);
	ret = devm_add_action_or_reset(dev, stop_work, &c->work);
	if (ret)
		return ret;
	poll(c);
	schedule_delayed_work(&c->work, msecs_to_jiffies(POLL_MS));
	dev_info(dev, "online %d, state %d, capacity %d%%, therm %s\n",
		 c->online, c->state, c->capacity, c->therm ? "yes" : "no");
	return 0;
}

static const struct of_device_id chg_of_match[] = {
	{ .compatible = "qcom,pm7250b-smb5-lite" },
	{ }
};
MODULE_DEVICE_TABLE(of, chg_of_match);

static struct platform_driver chg_driver = {
	.probe = chg_probe,
	.driver = {
		.name = "qcom-pm7250b-chg-lite",
		.of_match_table = chg_of_match,
	},
};
module_platform_driver(chg_driver);

MODULE_DESCRIPTION("PM7250B charger status / battery reporting (lite)");
MODULE_LICENSE("GPL");
