// SPDX-License-Identifier: GPL-2.0
/*
 * opd_lvts_probe - MT6897 LVTS register probe without DTB changes.
 *
 * Phase 1 is strictly read-only: ioremap the four LVTS windows from the
 * vendor DTS (AP 0x10315000, MCU 0x10316000, APU 0x19004000,
 * GPU 0x13ff0000; vendor reg order is AP,MCU,APU,GPU while the
 * domain enum is AP=0,MCU=1,APU=2,GPU=3), dump controller registers
 * and decode MSR0..3.
 *
 * Phase 2 only runs when phase 1 yields no raw data (or force_init=1):
 * it replays the vendor device_enable_and_init_v6 device-register
 * writes, then the init_controller_v5 TSSEL/CALSCALE/polling/filter
 * setup plus the sensing-point enable.  All those writes are volatile
 * and disappear on reboot.  No efuse, GPU power or clock writes.
 */

#include <linux/delay.h>
#include <linux/io.h>
#include <linux/iopoll.h>
#include <linux/kernel.h>
#include <linux/module.h>
#include <linux/swab.h>
#include <linux/types.h>

/* LVTS controller registers (vendor soc_temp_lvts.h) */
#define LVTS_MONCTL0		0x000
#define LVTS_MONCTL1		0x004
#define LVTS_MONCTL2		0x008
#define LVTS_MONINT		0x00C
#define LVTS_MONINTSTS		0x010
#define LVTS_MSRCTL0		0x038
#define LVTS_MSRCTL1		0x03C
#define LVTS_TSSEL		0x040
#define LVTS_CALSCALE		0x048
#define LVTS_ID			0x04C
#define LVTS_CONFIG		0x050
#define LVTS_EDATA0		0x054
#define LVTS_MSR0		0x090
#define LVTS_PROTCTL		0x0C0
#define LVTS_CLKEN		0x0E4
#define LVTS_RDATA0		0x0B0

#define LVTS_SINGLE_SENSE	BIT(9)
#define LVTS_DEVICE_ACCESS_STARTUS BIT(24)
#define LVTS_DEVICE_WRITE	(BIT(31) | BIT(30) | BIT(24) | \
				 BIT(17) | BIT(16))
#define LVTS_MSR_RAW_MASK	GENMASK(15, 0)
#define LVTS_MSR_VALID_BIT	BIT(16)
#define LVTS_DISABLE_SENSING_POINT (LVTS_SINGLE_SENSE | 0)

/* Vendor v2 coefficients (mt6897_lvts_data defaults) */
#define COF_A_T_SLP_GLD_V6	224280
#define COF_A_COUNT_R_GLD_V6	14698
#define COF_A_CONST_OFS_V6	280000
#define COF_A_OFS_V6		(COF_A_T_SLP_GLD_V6 - COF_A_CONST_OFS_V6)
#define COF_A_T_SLP_GLD_HT_V6	279280
#define COF_A_COUNT_R_GLD_HT_V6	18302
#define COF_A_CONST_OFS_HT_V6	170000
#define COF_A_OFS_HT_V6		(COF_A_T_SLP_GLD_HT_V6 - \
				 COF_A_CONST_OFS_HT_V6)

static int golden_temp = 57;
module_param(golden_temp, int, 0444);
MODULE_PARM_DESC(golden_temp, "NT golden temperature in degC (default 57, efuse word0 bswap bits7:0)");

static unsigned int count_r = COF_A_COUNT_R_GLD_V6;
module_param(count_r, uint, 0444);
MODULE_PARM_DESC(count_r, "count_r coefficient (default 14698)");

static int golden_temp_ht = 57;
module_param(golden_temp_ht, int, 0444);
MODULE_PARM_DESC(golden_temp_ht, "HT golden temperature in degC (default 57)");

static unsigned int count_ht = COF_A_COUNT_R_GLD_HT_V6;
module_param(count_ht, uint, 0444);
MODULE_PARM_DESC(count_ht, "HT count_r coefficient (default 18302)");

static bool force_init;
module_param(force_init, bool, 0644);
MODULE_PARM_DESC(force_init, "run vendor init even if read-only data exists");

static bool enable_clken = true;
module_param(enable_clken, bool, 0644);
MODULE_PARM_DESC(enable_clken, "clock-enable MCU3/APU0 CLKEN around a read and restore it");

static int poll_ms = 100;
module_param(poll_ms, int, 0644);
MODULE_PARM_DESC(poll_ms, "max wait after init for MSR data, milliseconds");

/* MT6897 devinfo/efuse controller, vendor efuse@11e80000 */
#define OPD_EFUSE_PHYS	0x11e80000

static void __iomem *opd_efuse_base;

struct opd_window {
	const char *name;
	phys_addr_t phys;
	void __iomem *base;
};

static struct opd_window opd_windows[] = {
	/* vendor mt6897.dts order is AP,MCU,APU,GPU */
	{ .name = "MCU", .phys = 0x10316000 },	/* 4 ctrls, tc 0..3 */
	{ .name = "AP",  .phys = 0x10315000 },	/* 3 ctrls, tc 4..6 */
	{ .name = "APU", .phys = 0x19004000 },
	{ .name = "GPU", .phys = 0x13ff0000 },
};

#define W_MCU	0
#define W_AP	1
#define W_APU	2
#define W_GPU	3

struct opd_ctrl {
	const char *name;
	const char *ts_prefix;
	unsigned int win;
	unsigned int off;
	unsigned int num_sensor;
	bool ht;		/* vendor CALI_HT controller */
	unsigned int period_unit;
	unsigned int group_delay;
	unsigned int filter_delay;
	unsigned int sensor_delay;
};

/* mt6897_tc_settings[] order and SET_TC_SPEED_IN_US() results */
static const struct opd_ctrl opd_ctrls[] = {
	{ "MCU0", "TS1", W_MCU, 0x000, 4, true,  1, 144, 1, 1 },
	{ "MCU1", "TS2", W_MCU, 0x100, 4, true,  1, 246, 1, 1 },
	{ "MCU2", "TS3", W_MCU, 0x200, 4, true,  1, 246, 1, 1 },
	{ "MCU3", "TS4", W_MCU, 0x300, 4, true,  1,   1, 1, 1 },
	{ "AP0",  "TS5", W_AP,  0x000, 4, false, 3,   6, 3, 3 },
	{ "AP1",  "TS6", W_AP,  0x100, 4, false, 1,  86, 3, 4 },
	{ "AP2",  "TS7", W_AP,  0x200, 4, false, 26, 240, 3, 240 },
	{ "APU0", "TS8", W_APU, 0x000, 2, false, 1,  86, 3, 4 },
	{ "GPU0", "TS9", W_GPU, 0x000, 2, false, 26, 240, 3, 240 },
};

static s64 opd_a_nt(unsigned int cr)
{
	return COF_A_OFS_V6 +
	       (s64)COF_A_CONST_OFS_V6 * cr / COF_A_COUNT_R_GLD_V6;
}

static s64 opd_a_ht(unsigned int cr)
{
	return COF_A_OFS_HT_V6 +
	       (s64)COF_A_CONST_OFS_HT_V6 * cr / COF_A_COUNT_R_GLD_HT_V6;
}

static int opd_temp_from_a(s64 a, unsigned int raw, int golden)
{
	if (!raw)
		return INT_MIN;

	return (int)((a << 14) / raw) + golden * 500 - (int)a;
}

static int opd_temp_nt(unsigned int raw)
{
	return opd_temp_from_a(opd_a_nt(count_r), raw, golden_temp);
}

static int opd_temp_ht(unsigned int raw)
{
	return opd_temp_from_a(opd_a_ht(count_ht), raw, golden_temp_ht);
}

/* poll the "Valid temperature" bit (MSR bit 16) like mainline lvts_thermal */
static u32 opd_read_msr(void __iomem *reg, bool *valid, unsigned int timeout_us)
{
	u32 val;
	int ret;

	ret = readl_poll_timeout(reg, val, val & LVTS_MSR_VALID_BIT,
				 100, timeout_us);
	*valid = !ret;
	return val;
}

static void __iomem *opd_base(const struct opd_ctrl *c)
{
	void __iomem *w = opd_windows[c->win].base;

	return w ? w + c->off : NULL;
}

/*
 * Read-only devinfo/efuse shadow probe.  The vendor DTS exposes
 * nvmem cells at byte offsets 0x310 (e_data1, 0x38 bytes),
 * 0x2d4 (e_data2, 0x28), 0x364 (e_data3, 0x4) and 0x2fc
 * (e_data4, 0x10) inside the devinfo provider at 0x11e80000.
 * Nothing is written here.
 */
struct opd_blob {
	const char *name;
	unsigned int off;
	unsigned int words;
};

static const struct opd_blob opd_efuse_blobs[] = {
	{ "words0-28", 0x000, 29 },
	{ "e_data1",   0x310, 14 },
	{ "e_data2",   0x2d4, 10 },
	{ "e_data3",   0x364, 1 },
	{ "e_data4",   0x2fc, 4 },
};

static void opd_efuse_region(const struct opd_blob *b)
{
	unsigned int val, i, nonzero = 0, all_ff = 0;

	pr_info("opd_lvts: EFUSE %s +0x%03x (%u words):", b->name, b->off,
		b->words);
	for (i = 0; i < b->words; i++) {
		val = readl(opd_efuse_base + b->off + 4 * i);
		pr_cont(" %08x", val);
		if (val)
			nonzero++;
		if (val == 0xffffffff)
			all_ff++;
	}
	pr_cont("\n");
	pr_info("opd_lvts: EFUSE %s +0x%03x summary nonzero=%u/%u "
		"all_zero=%d all_ff=%d\n",
		b->name, b->off, nonzero, b->words,
		nonzero == 0, all_ff == b->words);
}

static void opd_efuse_decode(const char *src, unsigned int off)
{
	u32 w0 = readl(opd_efuse_base + off);
	u32 w1 = readl(opd_efuse_base + off + 4);

	pr_info("opd_lvts: EFUSE decode %s word0=0x%08x cali_mode=%u "
		"golden_temp=%u golden_temp_ht=%u word1=0x%08x "
		"TS1_0_count_r=%u\n",
		src, w0, !!(w0 & BIT(31)), w0 & 0xff,
		(w0 >> 8) & 0xff, w1, w1 >> 16);
	pr_info("opd_lvts: EFUSE decode-bswap %s word0=0x%08x cali_mode=%u "
		"golden_temp=%u golden_temp_ht=%u word1=0x%08x "
		"TS1_0_count_r=%u\n",
		src, swab32(w0), !!(swab32(w0) & BIT(31)),
		swab32(w0) & 0xff, (swab32(w0) >> 8) & 0xff, swab32(w1),
		swab32(w1) >> 16);
}

static void opd_efuse_probe(void)
{
	int i;

	opd_efuse_base = ioremap(OPD_EFUSE_PHYS, 0x1000);
	if (!opd_efuse_base) {
		pr_err("opd_lvts: EFUSE ioremap 0x%08x failed\n",
		       OPD_EFUSE_PHYS);
		return;
	}

	pr_info("opd_lvts: EFUSE %pa remapped, read-only\n",
		&(phys_addr_t){ OPD_EFUSE_PHYS });

	for (i = 0; i < ARRAY_SIZE(opd_efuse_blobs); i++)
		opd_efuse_region(&opd_efuse_blobs[i]);

	/* efuse[0]: cali_mode bit31, golden_temp bits7:0;
	 * efuse[1] bits31:16: count_r[TS1_0].
	 */
	opd_efuse_decode("e_data1", 0x310);
	opd_efuse_decode("words0-28", 0x000);
	pr_info("opd_lvts: EFUSE logical map efuse[0..13]=+0x310, "
		"[14..23]=+0x2d4, [24]=+0x364, [25..28]=+0x2fc\n");
}

/*
 * Minimal, reversible CLKEN probe for the two controllers that read as
 * all-zero in the read-only phase: MCU3 (MCU+0x300) and APU0 (APU+0x000).
 * It only toggles CLKEN (0x0E4) and restores the original value; CONFIG,
 * EDATA, TSSEL and every other register stay untouched.
 */
static void opd_clken_one(const struct opd_ctrl *c)
{
	void __iomem *base = opd_base(c);
	u32 orig, rb, id, cfg, mon0, mon1, mon2;
	u32 edata[4], msr[4];
	int j;

	if (!base) {
		pr_err("opd_lvts: CLKEN %s window not mapped\n", c->name);
		return;
	}

	orig = readl(base + LVTS_CLKEN);
	if (orig & 1) {
		pr_info("opd_lvts: CLKEN %s orig=0x%08x (already enabled), "
			"read-only, no write\n", c->name, orig);
		rb = orig;
	} else {
		pr_info("opd_lvts: CLKEN %s orig=0x%08x, writel(1) then "
			"wait 2ms\n", c->name, orig);
		writel(1, base + LVTS_CLKEN);
		wmb();
		usleep_range(2000, 3000);
		rb = readl(base + LVTS_CLKEN);
	}

	id = readl(base + LVTS_ID) & 0xff;
	cfg = readl(base + LVTS_CONFIG);
	mon0 = readl(base + LVTS_MONCTL0);
	mon1 = readl(base + LVTS_MONCTL1);
	mon2 = readl(base + LVTS_MONCTL2);
	for (j = 0; j < 4; j++) {
		edata[j] = readl(base + LVTS_EDATA0 + 4 * j);
		msr[j] = readl(base + LVTS_MSR0 + 4 * j);
	}

	pr_info("opd_lvts: CLKEN %s readback=0x%08x id=0x%02x "
		"cfg=0x%08x mon0=0x%08x mon1=0x%08x mon2=0x%08x "
		"EDATA0..3=%08x %08x %08x %08x MSR0..3=%08x %08x %08x %08x\n",
		c->name, rb, id, cfg, mon0, mon1, mon2, edata[0], edata[1],
		edata[2], edata[3], msr[0], msr[1], msr[2], msr[3]);

	if (id == 0) {
		pr_err("opd_lvts: CLKEN %s id stays 0 after CLKEN=1 => "
		       "controller absent/unpowered on MT6897; not writing "
		       "any other register\n", c->name);
	} else {
		for (j = 0; j < c->num_sensor; j++) {
			u32 raw, val;
			bool valid;

			val = opd_read_msr(base + LVTS_MSR0 + 4 * j, &valid,
					   10000);
			raw = val & LVTS_MSR_RAW_MASK;
			if (!raw) {
				pr_info("opd_lvts: CLKEN %s/%s_%d msr=0x%08x "
					"raw=0 valid=0 (no data) edata=%u\n",
					c->name, c->ts_prefix, j, val,
					edata[j]);
				continue;
			}
			pr_info("opd_lvts: CLKEN %s/%s_%d msr=0x%08x raw=%u "
				"valid=%d temp_nt=%dmC temp_nt_edata=%dmC "
				"edata=%u\n",
				c->name, c->ts_prefix, j, val, raw, valid,
				opd_temp_nt(raw),
				opd_temp_from_a(opd_a_nt(edata[j]), raw,
						golden_temp),
				edata[j]);
		}
	}

	if (orig & 1) {
		pr_info("opd_lvts: CLKEN %s left unchanged=0x%08x "
			"(id=0x%02x cfg=0x%08x)\n",
			c->name, readl(base + LVTS_CLKEN),
			readl(base + LVTS_ID) & 0xff,
			readl(base + LVTS_CONFIG));
	} else {
		writel(orig, base + LVTS_CLKEN);
		wmb();
		usleep_range(1000, 2000);
		rb = readl(base + LVTS_CLKEN);
		pr_info("opd_lvts: CLKEN %s restored=0x%08x readback=0x%08x "
			"%s (id=0x%02x cfg=0x%08x)\n",
			c->name, orig, rb, rb == orig ? "OK" : "MISMATCH",
			readl(base + LVTS_ID) & 0xff,
			readl(base + LVTS_CONFIG));
	}
}

static void opd_clken_probe(void)
{
	pr_info("opd_lvts: CLKEN probe limited to MCU3 @0x10316300 "
		"(reversible; read-only if already enabled); APU0 skipped, "
		"confirmed unpowered\n");
	opd_clken_one(&opd_ctrls[3]);	/* MCU3, MCU+0x300 = 0x10316300 */
}

/* Returns true when at least one sensor produced a non-zero raw value. */
static bool opd_dump(const char *tag)
{
	bool any_raw = false;
	int i, j;

	for (i = 0; i < ARRAY_SIZE(opd_ctrls); i++) {
		const struct opd_ctrl *c = &opd_ctrls[i];
		void __iomem *base = opd_base(c);

		if (!base) {
			pr_err("opd_lvts: %s %s: window not mapped\n", tag,
			       c->name);
			continue;
		}

		pr_info("opd_lvts: %s %s @%s+0x%03x id=0x%02x cfg=0x%08x "
			"mon0=0x%08x mon1=0x%08x mon2=0x%08x "
			"msrctl0=0x%08x msrctl1=0x%08x tssel=0x%08x "
			"calscale=0x%08x clken=0x%08x protctl=0x%08x "
			"monint=0x%08x intsts=0x%08x\n",
			tag, c->name, opd_windows[c->win].name, c->off,
			readl(base + LVTS_ID) & 0xff,
			readl(base + LVTS_CONFIG),
			readl(base + LVTS_MONCTL0),
			readl(base + LVTS_MONCTL1),
			readl(base + LVTS_MONCTL2),
			readl(base + LVTS_MSRCTL0),
			readl(base + LVTS_MSRCTL1),
			readl(base + LVTS_TSSEL),
			readl(base + LVTS_CALSCALE),
			readl(base + LVTS_CLKEN),
			readl(base + LVTS_PROTCTL),
			readl(base + LVTS_MONINT),
			readl(base + LVTS_MONINTSTS));

		pr_info("opd_lvts: %s %s EDATA0..3=%08x %08x %08x %08x "
			"RDATA0..3=%08x %08x %08x %08x\n",
			tag, c->name,
			readl(base + LVTS_EDATA0 + 0x00),
			readl(base + LVTS_EDATA0 + 0x04),
			readl(base + LVTS_EDATA0 + 0x08),
			readl(base + LVTS_EDATA0 + 0x0C),
			readl(base + LVTS_RDATA0 + 0x00),
			readl(base + LVTS_RDATA0 + 0x04),
			readl(base + LVTS_RDATA0 + 0x08),
			readl(base + LVTS_RDATA0 + 0x0C));

		for (j = 0; j < c->num_sensor; j++) {
			u32 edata = readl(base + LVTS_EDATA0 + 4 * j);
			u32 raw, msr;
			bool valid;

			/* AP2/GPU use a 26-unit period and a long group
			 * interval, so give their valid bit more time.
			 */
			msr = opd_read_msr(base + LVTS_MSR0 + 4 * j, &valid,
					   c->period_unit >= 26 ?
					   100000 : 10000);
			raw = msr & LVTS_MSR_RAW_MASK;

			if (raw)
				any_raw = true;

			if (!raw) {
				pr_info("opd_lvts: %s %s/%s_%d msr=0x%08x "
					"raw=0 valid=0 (no data) edata=0x%08x\n",
					tag, c->name, c->ts_prefix, j, msr,
					edata);
				continue;
			}

			if (c->ht)
				pr_info("opd_lvts: %s %s/%s_%d msr=0x%08x "
					"raw=%u valid=%d temp_nt=%dmC "
					"temp_nt_edata=%dmC temp_ht=%dmC "
					"temp_ht_edata=%dmC edata=%u\n",
					tag, c->name, c->ts_prefix, j, msr,
					raw, valid, opd_temp_nt(raw),
					opd_temp_from_a(opd_a_nt(edata), raw,
							golden_temp),
					opd_temp_ht(raw),
					opd_temp_from_a(opd_a_ht(edata), raw,
							golden_temp_ht),
					edata);
			else
				pr_info("opd_lvts: %s %s/%s_%d msr=0x%08x "
					"raw=%u valid=%d temp_nt=%dmC "
					"temp_nt_edata=%dmC edata=%u\n",
					tag, c->name, c->ts_prefix, j, msr,
					raw, valid, opd_temp_nt(raw),
					opd_temp_from_a(opd_a_nt(edata), raw,
							golden_temp),
					edata);
		}
	}

	return any_raw;
}

static int opd_dev_write(void __iomem *base, unsigned int reg,
			 unsigned int val)
{
	u32 cfg;
	int ret;

	writel(LVTS_DEVICE_WRITE | (reg << 8) | val, base + LVTS_CONFIG);
	udelay(5);
	ret = readl_poll_timeout(base + LVTS_CONFIG, cfg,
				 !(cfg & LVTS_DEVICE_ACCESS_STARTUS), 2, 200);
	return ret;
}

/* vendor device_enable_and_init_v6 + init_controller_v5 (+ sensing on) */
static void opd_vendor_init(void)
{
	static const struct {
		u8 reg;
		u8 val;
	} v6_seq[] = {
		{ 0x03, 0x00 },	/* STOP_COUNTING_V4 */
		{ 0x07, 0xA6 },	/* SET_RG_TSFM_LPDLY_V4 */
		{ 0x05, 0x00 },	/* SET_COUNTING_WINDOW_20US1_V4 */
		{ 0x04, 0x47 },	/* SET_COUNTING_WINDOW_47US2 */
		{ 0x0A, 0x30 },	/* TSV2F_CHOP_CKSEL_AND_TSV2F_EN_V6_1 */
		{ 0x0B, 0x03 },	/* TSV2F_CHOP_CKSEL_AND_TSV2F_EN_V6_2 */
		{ 0x0C, 0xFF },	/* TSBG_DEM_CKSEL_X_TSBG_CHOP_EN_V6 */
		{ 0x09, 0x95 },	/* SET_TS_RSV_V6 */
		{ 0x08, 0xF1 },	/* SET_TS_CHOP_CTRL_V6 */
	};
	int i, j;

	pr_info("opd_lvts: INIT applying vendor minimal sequence; writes "
		"are volatile and cleared by reboot\n");

	for (i = 0; i < ARRAY_SIZE(opd_ctrls); i++) {
		const struct opd_ctrl *c = &opd_ctrls[i];
		void __iomem *base = opd_base(c);
		u32 mon1, mon2, mon0;

		if (!base)
			continue;

		for (j = 0; j < ARRAY_SIZE(v6_seq); j++) {
			if (opd_dev_write(base, v6_seq[j].reg, v6_seq[j].val))
				pr_err("opd_lvts: INIT %s CONFIG dev_reg "
				       "0x%02x timeout\n", c->name,
				       v6_seq[j].reg);
		}

		/* SET_DEVICE_SINGLE_MODE_V5, reg 0x06 */
		if (opd_dev_write(base, 0x06, 0xF8))
			pr_err("opd_lvts: INIT %s CONFIG dev_reg 0x06 "
			       "timeout\n", c->name);

		writel(0x13121110, base + LVTS_TSSEL);
		writel(0x00000300, base + LVTS_CALSCALE);

		mon1 = ((c->group_delay << 20) & GENMASK(29, 20)) |
		       (c->period_unit & GENMASK(9, 0));
		mon2 = ((c->filter_delay << 16) & GENMASK(25, 16)) |
		       (c->sensor_delay & GENMASK(9, 0));
		writel(mon1, base + LVTS_MONCTL1);
		writel(mon2, base + LVTS_MONCTL2);
		writel(0x0, base + LVTS_MSRCTL0);	/* LVTS_FILTER_1 */

		/* vendor enable_sensing_points(): bit9 + sensor bits */
		mon0 = LVTS_SINGLE_SENSE | (BIT(c->num_sensor) - 1);
		writel(mon0, base + LVTS_MONCTL0);
	}

	pr_info("opd_lvts: INIT wrote per controller: CONFIG(0x50)<-device "
		"regs {03=00,07=A6,05=00,04=47,0A=30,0B=03,0C=FF,09=95,"
		"08=F1,06=F8}; TSSEL(0x40)=0x13121110; "
		"CALSCALE(0x48)=0x00000300; MONCTL1(0x04)=period/group; "
		"MONCTL2(0x08)=filter/sensor; MSRCTL0(0x38)=0x0; "
		"MONCTL0(0x00)=0x200|sensor_mask\n");
}

static void opd_wait_and_dump(const char *tag)
{
	int waited = 0;

	/* wait for the monitoring loop to publish at least one raw value */
	while (waited < poll_ms) {
		int i, j;
		bool seen = false;

		for (i = 0; i < ARRAY_SIZE(opd_ctrls) && !seen; i++) {
			const struct opd_ctrl *c = &opd_ctrls[i];
			void __iomem *base = opd_base(c);

			if (!base)
				continue;
			for (j = 0; j < c->num_sensor; j++) {
				u32 val = readl(base + LVTS_MSR0 + 4 * j);

				if ((val & LVTS_MSR_VALID_BIT) &&
				    (val & LVTS_MSR_RAW_MASK)) {
					seen = true;
					break;
				}
			}
		}
		if (seen)
			break;
		msleep(10);
		waited += 10;
	}

	pr_info("opd_lvts: %s dump after %d ms wait\n", tag, waited);
	opd_dump(tag);
}

static int __init opd_lvts_probe_init(void)
{
	bool ro_data;
	int i;

	pr_info("opd_lvts: MT6897 LVTS probe, read-only first; params "
		"golden_temp=%d count_r=%u golden_temp_ht=%d count_ht=%u "
		"force_init=%d enable_clken=%d\n",
		golden_temp, count_r, golden_temp_ht, count_ht, force_init,
		enable_clken);

	for (i = 0; i < ARRAY_SIZE(opd_windows); i++) {
		opd_windows[i].base = ioremap(opd_windows[i].phys, 0x1000);
		if (!opd_windows[i].base)
			pr_err("opd_lvts: ioremap %s %pa failed\n",
			       opd_windows[i].name, &opd_windows[i].phys);
		else
			pr_info("opd_lvts: ioremap %s %pa -> %px\n",
				opd_windows[i].name,
				&opd_windows[i].phys,
				opd_windows[i].base);
	}

	opd_efuse_probe();

	ro_data = opd_dump("RO");
	pr_info("opd_lvts: RO result: %s\n",
		ro_data ? "non-zero MSR raw data present" :
			  "all sensor MSR raw values are 0");

	if (enable_clken)
		opd_clken_probe();
	else
		pr_info("opd_lvts: enable_clken=0, skipping CLKEN probe\n");
	if (!ro_data || force_init) {
		opd_vendor_init();
		opd_wait_and_dump("INIT");
	} else {
		pr_info("opd_lvts: skipping vendor init because read-only "
			"phase produced data (force_init=1 overrides)\n");
	}

	return 0;
}

static void __exit opd_lvts_probe_exit(void)
{
	int i;

	for (i = 0; i < ARRAY_SIZE(opd_windows); i++) {
		if (opd_windows[i].base) {
			iounmap(opd_windows[i].base);
			opd_windows[i].base = NULL;
		}
	}
	if (opd_efuse_base) {
		iounmap(opd_efuse_base);
		opd_efuse_base = NULL;
	}
	pr_info("opd_lvts: unloaded, no hardware state restored "
		"(init writes are volatile until reboot)\n");
}

module_init(opd_lvts_probe_init);
module_exit(opd_lvts_probe_exit);

MODULE_LICENSE("GPL");
MODULE_DESCRIPTION("MT6897 LVTS read-only probe (no DTB changes)");
MODULE_AUTHOR("opd");
