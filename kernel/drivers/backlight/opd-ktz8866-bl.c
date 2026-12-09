// SPDX-License-Identifier: GPL-2.0
/*
 * opd-ktz8866-bl.c - OPD2407 (OnePlus Pad 3) KTZ8866 backlight on the
 * real MT6897 I2C controllers.
 *
 * M0 r168
 * -------
 * Up to r167 this driver bit-banged both buses by poking the MT6897 pin
 * controller registers at 0x10005000 (GPIO149/150 = SCL6/SDA6 and
 * GPIO159/160 = SCL11/SDA11) because the board DT had no i2c6/i2c11 nodes.
 * Those four pins are now owned by the hardware controllers
 *   i2c6  @ 0x11280000, 400 kHz, SCL/SDA = GPIO149/150  (also the four
 *         AW88261 speaker amps at 0x34..0x37, ps5170 at 0x28, ...)
 *   i2c11 @ 0x11b73000, 100 kHz, SCL/SDA = GPIO159/160  (second KTZ8866)
 * so this driver is a plain I2C client: it finds the two adapters through
 * their of_node and talks to KTZ8866 @0x11 on each of them.  The bit-bang
 * machinery, the raw pinctrl register access and the private i2c_adapters
 * are gone; the charger's i2c-pio adapter (GPIO147/148) is untouched.
 *
 * There is no DT node for the backlight itself (the vendor DT has
 * backlight@11 under both buses, but upstream kinetic,ktz8866 demands
 * vddpos/vddneg regulators this board does not describe).  Dual-panel
 * brightness control (both chips always get the same value) stays here,
 * as does the saved-brightness restore.
 *
 * Register map (KTZ8866), see drivers/video/backlight/ktz8866.c upstream and
 * the vendor driver drivers/gpu/drm/panel/ktz8866.c:
 *   0x02 BL_CFG1   0x03 BL_CFG2   0x04 BL_BRT_LSB (3 bit)
 *   0x05 BL_BRT_MSB (8 bit)       0x08 BL_EN     0x09 LCD_BIAS_CFG1
 *   0x0C LCD_BOOST_CFG  0x0D OUTP_CFG  0x0E OUTN_CFG
 *   0x11 BL_OPTION2     0x15 PWM_RAMP_TIME (full-scale current)
 * Brightness is the 11-bit value {0x05, 0x04}, full scale 2047.
 *
 * Failure policy: if the adapters are not there the module refuses to load
 * (clear -ENODEV) instead of silently leaving the panel uncontrollable.
 * The KTZ8866 keeps its registers when we are not loaded, so the panel keeps
 * the level the bootloader set - it never goes dark because of us.
 */

#include <linux/backlight.h>
#include <linux/delay.h>
#include <linux/err.h>
#include <linux/fs.h>
#include <linux/i2c.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/of.h>
#include <linux/types.h>

#define KTZ8866_ADDR		0x11
#define KTZ_MAX_BRIGHTNESS	2047

#define KTZ_BL_CFG2		0x03
#define KTZ_BRT_LSB		0x04
#define KTZ_BRT_MSB		0x05
#define KTZ_BL_EN		0x08
#define KTZ_BL_EN_BIT		0x40	/* BL enable, keep the sink mask */
#define KTZ_BL_EN_FALLBACK	0x5F	/* 5 sinks + BL en, vendor default */
#define KTZ_RAMP_OFF		0xFD	/* 640 ms ramp, used for bl == 0 */

/* M0 r168: the two hardware controllers, by DT path (bus numbers vary) */
#define OPD_I2C6_NODE		"/soc/i2c@11280000"
#define OPD_I2C6_NODE_BASE	"/soc@0/i2c@11280000"
#define OPD_I2C11_NODE		"/soc/i2c@11b73000"
#define OPD_I2C11_NODE_BASE	"/soc@0/i2c@11b73000"

struct opd_bus {
	const char *name;
	const char *node_path;
	const char *node_path_alt;	/* pre-r246 DTB, bus named soc@0 */
	struct i2c_adapter *adap;	/* NULL until found              */
	bool acked;			/* KTZ8866 answered              */
	u8 bl_en;			/* cached 0x08 value             */
	struct mutex lock;
};

static struct opd_bus opd_buses[] = {
	{ .name = "i2c6",  .node_path = OPD_I2C6_NODE,  .node_path_alt = OPD_I2C6_NODE_BASE  },
	{ .name = "i2c11", .node_path = OPD_I2C11_NODE, .node_path_alt = OPD_I2C11_NODE_BASE },
};

static bool dual = true;
module_param(dual, bool, 0444);
MODULE_PARM_DESC(dual, "Drive both KTZ8866 (i2c6 + i2c11). Default 1.");

static bool register_backlight = true;
module_param(register_backlight, bool, 0444);
MODULE_PARM_DESC(register_backlight,
		 "Register /sys/class/backlight entry. 0 = probe/dump only.");

static bool dump_regs = true;
module_param(dump_regs, bool, 0444);
MODULE_PARM_DESC(dump_regs, "Dump KTZ8866 registers 0x00..0x15 at load.");

static unsigned int initial_brightness = 0;
module_param(initial_brightness, uint, 0444);
MODULE_PARM_DESC(initial_brightness,
		 "Brightness to force at load, 0 = keep what the bootloader set.");

/* ------------------------------------------------------------------ */
/* KTZ8866 register helpers (same wire format as the bit-bang version) */
/* ------------------------------------------------------------------ */

static int ktz_write(struct opd_bus *b, u8 reg, u8 val)
{
	u8 buf[2] = { reg, val };
	struct i2c_msg msg = {
		.addr = KTZ8866_ADDR,
		.flags = 0,
		.len = 2,
		.buf = buf,
	};
	int i, ret;

	for (i = 0; i < 3; i++) {
		mutex_lock(&b->lock);
		ret = i2c_transfer(b->adap, &msg, 1) == 1 ? 0 : -EIO;
		mutex_unlock(&b->lock);
		if (!ret)
			return 0;
		usleep_range(200, 500);
	}
	return -EIO;
}

static int ktz_read(struct opd_bus *b, u8 reg, u8 *val)
{
	u8 r = reg;
	struct i2c_msg msgs[2] = {
		{ .addr = KTZ8866_ADDR, .flags = 0, .len = 1, .buf = &r },
		{ .addr = KTZ8866_ADDR, .flags = I2C_M_RD, .len = 1, .buf = val },
	};
	int i, ret;

	for (i = 0; i < 3; i++) {
		mutex_lock(&b->lock);
		ret = i2c_transfer(b->adap, msgs, 2) == 2 ? 0 : -EIO;
		mutex_unlock(&b->lock);
		if (!ret)
			return 0;
		usleep_range(200, 500);
	}
	return -EIO;
}

/* ------------------------------------------------------------------ */
/* backlight                                                           */
/* ------------------------------------------------------------------ */

/*
 * Brightness persistence, write side only.  systemd-backlight@... is the one
 * and only restore path (it saves at shutdown and restores at boot); this file
 * is the last level actually applied, kept for inspection and for a manual /
 * crash fallback.  Do not move the save into a workqueue: kworkers run with
 * the emptied initramfs root and cannot open files from the real root.
 *
 * The save must also not depend on the caller's mount namespace.  GNOME 51
 * drives the brightness slider through systemd-logind's
 * Session.SetBrightness(), and logind runs with ProtectSystem=strict, so "/"
 * is read-only in its mount namespace: a plain filp_open()/kernel_write()
 * there fails with -EROFS and the value is silently lost (observed 2026-11-24
 * while dragging the GNOME slider).  Open the file once from a context that
 * can see the real root and reuse the open file: writes go through the cached
 * mount, not through current->fs.
 *
 * The content is fixed width ("%07u\n", 8 bytes) so every save overwrites the
 * same bytes; no truncate is needed (vfs_truncate() would check the current
 * task's credentials, which is not the context that opened the file).
 */
#define OPD_BL_SAVE_PATH	"/var/lib/opd-backlight-brightness"

static struct file *opd_bl_save_file;
static DEFINE_MUTEX(opd_bl_save_lock);
static unsigned int opd_bl_saved_value;
static bool opd_bl_save_warned;

static void opd_bl_save(unsigned int v)
{
	struct file *f;
	loff_t pos = 0;
	char buf[16];
	int len, ret;

	mutex_lock(&opd_bl_save_lock);

	if (!opd_bl_save_file) {
		f = filp_open(OPD_BL_SAVE_PATH, O_WRONLY | O_CREAT, 0644);
		if (IS_ERR(f)) {
			if (!opd_bl_save_warned) {
				pr_info("opd-bl: cannot open %s yet (%ld)\n",
					OPD_BL_SAVE_PATH, PTR_ERR(f));
				opd_bl_save_warned = true;
			}
			mutex_unlock(&opd_bl_save_lock);
			return;
		}
		opd_bl_save_file = f;
	}

	if (v == opd_bl_saved_value) {
		mutex_unlock(&opd_bl_save_lock);
		return;
	}

	f = opd_bl_save_file;
	len = scnprintf(buf, sizeof(buf), "%07u\n", v);
	ret = kernel_write(f, buf, len, &pos);
	if (ret == len)
		opd_bl_saved_value = v;
	else
		pr_warn_ratelimited("opd-bl: brightness save failed (%d)\n",
				    ret);

	mutex_unlock(&opd_bl_save_lock);
}

static int opd_bl_update_status(struct backlight_device *bd)
{
	unsigned int bl = backlight_get_brightness(bd);
	int attempt, i, ret, done;

	/* Remember the user's level, not the 0 seen while the panel blanks. */
	if (!backlight_is_blank(bd))
		opd_bl_save(min_t(unsigned int, bd->props.brightness,
				  KTZ_MAX_BRIGHTNESS));

	if (bl > KTZ_MAX_BRIGHTNESS)
		bl = KTZ_MAX_BRIGHTNESS;

	/*
	 * Both halves must always carry the same value.  A single failed
	 * transfer used to leave one KTZ8866 at the old level (visible as
	 * uneven brightness), so retry the whole pair before giving up.
	 */
	for (attempt = 0; attempt < 3; attempt++) {
		ret = 0;
		done = 0;

		for (i = 0; i < ARRAY_SIZE(opd_buses); i++) {
			struct opd_bus *b = &opd_buses[i];

			if (!b->acked)
				continue;
			if (!dual && i > 0)
				continue;
			done++;

			if (bl == 0) {
				/* vendor order: slow ramp, then zero the duty */
				ret |= ktz_write(b, KTZ_BL_CFG2, KTZ_RAMP_OFF);
				ret |= ktz_write(b, KTZ_BRT_LSB, 0);
				ret |= ktz_write(b, KTZ_BRT_MSB, 0);
				continue;
			}

			/* keep the sink mask the bootloader chose, just make sure
			 * the BL enable bit is set (vendor: 0x4F/0x5F).
			 */
			if (!b->bl_en) {
				u8 v = 0;

				if (!ktz_read(b, KTZ_BL_EN, &v) && (v & 0x1f))
					b->bl_en = v | KTZ_BL_EN_BIT;
				else
					b->bl_en = KTZ_BL_EN_FALLBACK;
			}
			ret |= ktz_write(b, KTZ_BL_EN, b->bl_en);
			ret |= ktz_write(b, KTZ_BRT_LSB, bl & 0x7);
			ret |= ktz_write(b, KTZ_BRT_MSB, (bl >> 3) & 0xff);
		}

		if (!ret)
			return 0;
		usleep_range(1000, 2000);
	}

	if (!done)
		return -ENXIO;

	return -EIO;
}

static const struct backlight_ops opd_bl_ops = {
	.update_status = opd_bl_update_status,
};

static struct backlight_device *opd_bl;

/* ------------------------------------------------------------------ */
/* probe / init                                                        */
/* ------------------------------------------------------------------ */

static int opd_bus_lookup(struct opd_bus *b)
{
	struct device_node *np;
	struct i2c_adapter *adap;

	mutex_init(&b->lock);

	np = of_find_node_by_path(b->node_path);
	if (!np && b->node_path_alt)
		np = of_find_node_by_path(b->node_path_alt);
	if (!np) {
		pr_err("opd-bl: %s: DT node %s not found (is the r168 DTB loaded?)\n",
		       b->name, b->node_path);
		return -ENODEV;
	}

	adap = of_find_i2c_adapter_by_node(np);
	of_node_put(np);
	if (!adap) {
		pr_err("opd-bl: %s: no i2c adapter bound to %s (i2c-mt65xx probe failed?)\n",
		       b->name, b->node_path);
		return -ENODEV;
	}

	b->adap = adap;
	pr_info("opd-bl: %s: %s -> adapter %d (%s)\n",
		b->name, b->node_path, i2c_adapter_id(adap), adap->name);

	return 0;
}

static void opd_bus_probe_chip(struct opd_bus *b)
{
	u8 dump[0x16];
	u8 id = 0;
	int i, ret;

	/* one ACK probe: read DEVICE_ID (0x01) */
	ret = ktz_read(b, 0x01, &id);
	if (ret) {
		pr_warn("opd-bl: %s: no ACK from KTZ8866@0x%02x (%d)\n",
			b->name, KTZ8866_ADDR, ret);
		return;
	}
	b->acked = true;
	pr_info("opd-bl: %s: KTZ8866@0x%02x ACK, DEVICE_ID=0x%02x\n",
		b->name, KTZ8866_ADDR, id);

	if (!dump_regs)
		return;

	for (i = 0; i < ARRAY_SIZE(dump); i++) {
		dump[i] = 0xff;
		ktz_read(b, i, &dump[i]);
	}
	pr_info("opd-bl: %s regs 00..15:"
		" %02x %02x %02x %02x %02x %02x %02x %02x"
		" %02x %02x %02x %02x %02x %02x %02x %02x"
		" %02x %02x %02x %02x %02x %02x\n", b->name,
		dump[0x00], dump[0x01], dump[0x02], dump[0x03],
		dump[0x04], dump[0x05], dump[0x06], dump[0x07],
		dump[0x08], dump[0x09], dump[0x0a], dump[0x0b],
		dump[0x0c], dump[0x0d], dump[0x0e], dump[0x0f],
		dump[0x10], dump[0x11], dump[0x12], dump[0x13],
		dump[0x14], dump[0x15]);
}

static void opd_buses_put(void)
{
	int i;

	for (i = 0; i < ARRAY_SIZE(opd_buses); i++) {
		if (opd_buses[i].adap)
			i2c_put_adapter(opd_buses[i].adap);
		opd_buses[i].adap = NULL;
		opd_buses[i].acked = false;
	}
}

static int __init opd_bl_init(void)
{
	struct backlight_properties props;
	unsigned int bl = 1023;
	int i, ret;

	pr_info("opd-bl: loading (dual=%d register_backlight=%d), hardware i2c6/i2c11\n",
		dual, register_backlight);

	for (i = 0; i < ARRAY_SIZE(opd_buses); i++) {
		ret = opd_bus_lookup(&opd_buses[i]);
		if (ret)
			goto err_put;
	}

	for (i = 0; i < ARRAY_SIZE(opd_buses); i++)
		opd_bus_probe_chip(&opd_buses[i]);

	if (dual && !opd_buses[1].acked)
		pr_warn("opd-bl: i2c11 KTZ8866 did not answer, right half stays at bootloader level\n");

	if (!register_backlight)
		return 0;

	if (!opd_buses[0].acked && !opd_buses[1].acked)
		pr_warn("opd-bl: no KTZ8866 answered, brightness writes will fail\n");

	/* keep the level the bootloader left, unless told otherwise */
	if (opd_buses[0].acked) {
		u8 lsb = 0, msb = 0;

		if (!ktz_read(&opd_buses[0], KTZ_BRT_LSB, &lsb) &&
		    !ktz_read(&opd_buses[0], KTZ_BRT_MSB, &msb))
			bl = ((msb << 3) | (lsb & 0x7)) & KTZ_MAX_BRIGHTNESS;
	}
	if (initial_brightness)
		bl = min(initial_brightness, (unsigned int)KTZ_MAX_BRIGHTNESS);

	memset(&props, 0, sizeof(props));
	props.type = BACKLIGHT_RAW;
	props.max_brightness = KTZ_MAX_BRIGHTNESS;
	props.brightness = bl;
	props.scale = BACKLIGHT_SCALE_LINEAR;

	opd_bl = backlight_device_register("opd-ktz8866", NULL, NULL,
					   &opd_bl_ops, &props);
	if (IS_ERR(opd_bl)) {
		ret = PTR_ERR(opd_bl);
		opd_bl = NULL;
		pr_err("opd-bl: backlight_device_register failed: %d\n", ret);
		goto err_put;
	}
	pr_info("opd-bl: /sys/class/backlight/opd-ktz8866 ready, brightness=%u/%u\n",
		bl, KTZ_MAX_BRIGHTNESS);

	/*
	 * Force both halves to the value read from the master.  A boot write
	 * that raced with the charger bus could have updated only one chip,
	 * which shows up as a brighter left or right half until the next
	 * brightness change.
	 */
	backlight_update_status(opd_bl);
	return 0;

err_put:
	opd_buses_put();
	return ret;
}

static void __exit opd_bl_exit(void)
{
	if (opd_bl) {
		backlight_device_unregister(opd_bl);
		opd_bl = NULL;
	}

	mutex_lock(&opd_bl_save_lock);
	if (opd_bl_save_file) {
		filp_close(opd_bl_save_file, NULL);
		opd_bl_save_file = NULL;
	}
	mutex_unlock(&opd_bl_save_lock);

	/* pins belong to the i2c-mt65xx controllers now; nothing to restore */
	opd_buses_put();
	pr_info("opd-bl: unloaded\n");
}

module_init(opd_bl_init);
module_exit(opd_bl_exit);

MODULE_DESCRIPTION("OPD2407 KTZ8866 dual backlight on hardware i2c6/i2c11");
MODULE_AUTHOR("OPD2407 port");
MODULE_LICENSE("GPL");