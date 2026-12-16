// SPDX-License-Identifier: GPL-2.0
/*
 * opd-mt6375 - minimal MT6375 charger / OTG driver for the OPD2407
 *
 * The MT6375 MFD owns both I2C addresses and provides a shared banked
 * regmap and IRQ domain. This board-specific child handles charging and
 * OTG while the TCPC child owns Type-C and PD state.
 *
 *   bank 1 (PMU / charger / chg-ADC), register offsets 0x100-0x1ff
 *   8-bit register offset, 8-bit value, no page register, no unlock for
 *   normal charger registers.
 *
 * DT:  charger@34 { compatible = "mediatek,mt6375"; reg = <0x34>; }
 * The 16-bit "vendor" register numbers in the documentation (0x1E0, ...)
 * are (bank << 8) | offset; only the low byte ever goes on the wire.
 *
 * The parent MFD regmap uses raw i2c_transfer(), supported by this board's
 * GPIO-PIO I2C adapter; no child drives the bus pins independently.
 *
 * Defaults are deliberately harmless: dry_run=1.  In that mode no
 * charger or OTG register is ever written; the only writes are the ADC
 * enable / one-shot trigger (0xA4 / 0xA6), which are needed to obtain
 * VBUS/IBUS/IBAT at all - without them the ADC result registers hold
 * stale values from whatever ran before.  adc_en=0 removes even those.
 *
 * Measured on the board (R4 report): DEV_INFO=0x72, VBUS ~5018 mV,
 * IBUS ~405 mA, IC_STAT=4 (fast), PORT_STAT=6 (SDP).
 *
 * OTG boost is not the same thing as being a Type-C source: the charger
 * block raises VBUS, but the TCPC block (same chip, slave 0x4e) decides
 * what CC1/CC2 present.  `tcpc_role` and the OTG sequence program it, so
 * a dock sees Rp, treats the port as a host and enables its own hub.
 */

#define pr_fmt(fmt) "opd-mt6375: " fmt

#include <linux/bits.h>
#include <linux/delay.h>
#include <linux/device.h>
#include <linux/errno.h>
#include <linux/interrupt.h>
#include <linux/init.h>
#include <linux/io.h>
#include <linux/kernel.h>
#include <linux/mfd/mt6375.h>
#include <linux/math.h>
#include <linux/minmax.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/of.h>
#include <linux/power_supply.h>
#include <linux/platform_device.h>
#include <linux/phy/phy.h>
#include <linux/regmap.h>
#include <linux/regulator/driver.h>
#include <linux/slab.h>
#include <linux/string.h>
#include <linux/sysfs.h>
#include <linux/thermal.h>
#include <linux/types.h>
#include <linux/usb/tcpci.h>
#include <linux/usb/tcpm.h>
#include <linux/usb/typec.h>
#include <linux/workqueue.h>

#include "opd-mt6375-zcv.h"
#include "opd-mt6375.h"

/* ------------------------------------------------------------------ */
/* bank 1 registers (8-bit offsets on slave 0x34)                     */
/* ------------------------------------------------------------------ */

#define MT6375_REG_DEV_INFO	0x00	/* [7:4] VID=0x7, [3:0] rev */
#define MT6375_PMU_REG(reg)	(MT6375_PMU_BANK + (reg))
#define MT6375_REG_HIDDEN	0x07	/* write 0x69: hidden mode */
#define MT6375_REG_TOP1		0x20	/* b0 CHG_EN, b1 BUCK_EN, b2 OTG_EN */
#define MT6375_REG_TOP2		0x21	/* [7:6] CLK_FREQ */
#define MT6375_REG_AICR		0x22	/* [6:0] 100 + 25*(c-2) mA */
#define MT6375_REG_BC12_FUNC	0x50	/* PMU 0x150: F_BC12_EN = bit7 */
#define MT6375_BC12_EN		BIT(7)
#define MT6375_REG_MIVR		0x23	/* [6:0] 3900 + 100*c mV */
#define MT6375_REG_VCHG		0x25	/* [6:0] 3900 + 10*c mV, b7 VREC */
#define MT6375_REG_ICHG		0x26	/* [5:0] 300 + 50*(c-6) mA */
#define MT6375_REG_EOC		0x28	/* [7:4] 100 + 50*(c-1) mA, b1 TE */
#define MT6375_REG_VSYS		0x29	/* b7 bleed disable */
#define MT6375_REG_OTG_LBP	0x30	/* [3:0] 2700 + 100*(c-4) mV */
#define MT6375_REG_WDT		0x2A	/* b3 EN, [1:0] timeout */
#define MT6375_REG_OTG_V		0x31	/* [5:0] 4850 + 25*(c-20) mV */
#define MT6375_REG_OTG_C		0x32	/* [2:0] current limit code */
#define MT6375_REG_IC_STAT	0x34	/* [3:0] 4=fast, 15=OTG */
#define MT6375_REG_DUMY0	0x35	/* [1:0] COMP_CLAMP (hidden) */
#define MT6375_REG_HD_BUCK5	0x40	/* [7:6] BUCK_RAMPOFT (hidden) */
#define MT6375_REG_CHG_IRQ3	0xD3	/* b0 OTG_FAULT, b1 OTG_LBP, b2 OTG_CC,
					 * b7 FL_BC12_DN (PMU hwirq 31), W1C
					 */
#define MT6375_FL_BC12_DN	BIT(7)
#define MT6375_REG_PORT_STAT	0x51	/* [3:0] 6=SDP, 7=CDP, 8=DCP */
#define MT6375_REG_ADC_CFG1	0xA4	/* b7 ADCEN */
#define MT6375_REG_ADC_CFG3	0xA6	/* [7:4] one-shot channel */
#define MT6375_REG_ADC_BASE	0xAA	/* chan 1..: 0xAA + (chan-1)*2 */
#define MT6375_REG_PWR_RDY	0xE0	/* b0 ST_PWR_RDY (VBUS good) */

#define MT6375_VID		0x7
#define MT6375_HIDDEN_UNLOCK	0x69

/* BC1.2 completion window: PMU fl_bc12_dn + SDP/CDP retest, vendor style */
#define MT6375_BC12_TIMEOUT_MS	3000
#define MT6375_BC12_RETRY_CNT	3
#define MT6375_BC12_RESTART_MS	20	/* BC12_EN 1->0->1 settle */
/*
 * Delay before falling back to BC1.2 on a new VBUS.  A PD source sends
 * Source_Capabilities within a few hundred ms; the dock's controller took
 * ~2.4 s on this board.  Waiting keeps D+/D- on the SoC for a data partner
 * instead of moving them to the PMU, which kills USB2 behind a dock.
 */
#define MT6375_PD_WAIT_MS	3500
/*
 * Input current at a fresh VBUS attach.  The port may still be a 5 V
 * source with a tiny budget (this dock's 5 V pass-through collapses
 * above ~1 A), and drawing that much makes it cycle VBUS for tens of
 * seconds instead of moving to 9 V.  Stay at 500 mA until BC1.2 or a
 * PD contract tells us what the source can really deliver.
 */
#define MT6375_AICR_ATTACH_GUARD	500

#define MT6375_ADC_CH_VBUS	1	/* x 6.25 mV */
#define MT6375_ADC_CH_VSYS	3	/* x 1.25 mV */
#define MT6375_ADC_CH_VBAT	4	/* x 1.25 mV */
#define MT6375_ADC_CH_IBUS	5	/* x 2.5 mA */
#define MT6375_ADC_CH_IBAT	6	/* x 2.5 mA */
#define MT6375_ADC_CH_TEMPJC	8	/* PMU die temp; raw - 56 = degC */

#define MT6375_IC_SLEEP		0
#define MT6375_IC_VBUS_RDY	1
#define MT6375_IC_TRICKLE	2
#define MT6375_IC_PRE		3
#define MT6375_IC_FAST		4
#define MT6375_IC_EOC		5
#define MT6375_IC_BKGND	6
#define MT6375_IC_DONE		7
#define MT6375_IC_FAULT		8
#define MT6375_IC_OTG		15

/* ------------------------------------------------------------------ */
/* MT6375 TCPC - TCPCI 1.0, slave 0x4E, bank 0                        */
/*                                                                    */
/* The charger block (0x34) can boost VBUS, but that says nothing     */
/* about what the Type-C port presents on CC.  Until ROLE_CTRL says   */
/* Rp the dock still sees a sink (Rd) and never enables its hub.      */
/* ------------------------------------------------------------------ */

#define TCPC_REG_VID		0x00	/* 16 bit, little endian */
#define TCPC_REG_PID		0x02	/* 16 bit, little endian */
#define TCPC_REG_ALERT		0x10	/* 16 bit, little endian */
#define TCPC_REG_ALERT_MASK	0x12	/* 16 bit, little endian */
#define TCPC_REG_POWER_STATUS_MASK 0x14
#define TCPC_REG_FAULT_MASK	0x15
#define TCPC_REG_EXT_MASK	0x16
#define TCPC_REG_TCPC_CTRL	0x19
#define TCPC_REG_ROLE_CTRL	0x1a
#define TCPC_REG_POWER_CTRL	0x1c
#define TCPC_REG_CC_STATUS	0x1d
#define TCPC_REG_POWER_STATUS	0x1e
#define TCPC_REG_FAULT_STATUS	0x1f
#define TCPC_REG_EXT_STATUS	0x20
#define TCPC_REG_COMMAND	0x23
#define TCPC_REG_MTST1		0x9f	/* private: b1 VBUS80, b5 VBUSVALID */
#define TCPC_REG_PRIV_BASE	0x91	/* private block 0x91..0x9e */
#define TCPC_REG_PRIV_LEN	14

#define TCPC_REG_PHYCTRL1	0x80
#define TCPC_REG_PHYCTRL2	0x81
#define TCPC_REG_PHYCTRL3	0x82
#define TCPC_REG_PHYCTRL7	0x86
#define TCPC_REG_VCONCTRL3	0x8c
#define TCPC_REG_PHYCTRL9	0xac
#define TCPC_REG_TCPCCTRL1	0xb1
#define TCPC_REG_TCPCCTRL2	0xb2
#define TCPC_REG_TCPCCTRL3	0xb3	/* 16 bit LE, 0xb3 = low, 0xb4 = high */
#define TCPC_REG_TCPCCTRL4	0xb4
#define TCPC_REG_WATCHDOGCTRL	0xbe
#define TCPC_REG_HILOCTRL9	0xc8
#define TCPC_REG_SHIELDCTRL1	0xca
#define TCPC_REG_FODCTRL	0xcf

#define TCPC_VID_EXPECT		0x29cf
#define TCPC_PID_EXPECT		0x6375

/* ROLE_CTRL[1:0] = CC1, [3:2] = CC2, [5:4] = RpVal, bit6 = DRP */
#define TCPC_CC_RA		0
#define TCPC_CC_RP		1
#define TCPC_CC_RD		2
#define TCPC_CC_OPEN		3


#define TCPC_TCPCCTRL3_VAL	0x0134	/* RP duty 30 % */

/* ------------------------------------------------------------------ */
/* module parameters - all defaults safe (dry_run = read only)        */
/* ------------------------------------------------------------------ */

static int dry_run = 1;
module_param(dry_run, int, 0644);
MODULE_PARM_DESC(dry_run, "1 = never write charger/OTG registers (default)");

static int poll_ms = 2000;
module_param(poll_ms, int, 0644);
MODULE_PARM_DESC(poll_ms, "status/ADC poll interval in ms (default 2000)");

static int aicr_sdp = 500;
module_param(aicr_sdp, int, 0644);
MODULE_PARM_DESC(aicr_sdp, "input current limit for SDP, mA (default 500)");

/*
 * Stock takes 3 A from a 3 A Type-C current / DCP (buntos 0174, measured
 * 3000 mA on stock).  AICR is only a ceiling: the MIVR loop folds the
 * input current back if a weaker source droops, so a 1 A DCP still works.
 */
static int aicr_dcp = 3000;
module_param(aicr_dcp, int, 0644);
MODULE_PARM_DESC(aicr_dcp, "input current limit for DCP/CDP, mA (default 3000)");

/*
 * Conservative input limit programmed the moment VBUS appears, before the
 * port type or a PD contract is known.  A pass-through dock whose upstream
 * PDO is only 5 V/1.5 A collapses its VBUS (down to ~3.2 V) if the tablet
 * starts drawing at the chip's reset default; the resulting VBUS edges reset
 * the TCPC block and the dock never settles.  Raising the limit later, when
 * the contract says 3 A, is harmless.
 */
static int aicr_boot = 1000;
module_param(aicr_boot, int, 0644);
MODULE_PARM_DESC(aicr_boot,
		 "input current limit right after VBUS appears, mA (default 1000)");

/* Stock charge current is 3 A with a 3 A input (buntos 0174). */
static int ichg_ma = 3000;
module_param(ichg_ma, int, 0644);
MODULE_PARM_DESC(ichg_ma, "fast charge current, mA (default 3000)");

static int cv_mv = 4450;
module_param(cv_mv, int, 0644);
MODULE_PARM_DESC(cv_mv, "constant charge voltage, mV (default 4450)");

static int ieoc_ma = 150;
module_param(ieoc_ma, int, 0644);
MODULE_PARM_DESC(ieoc_ma, "charge termination current, mA (default 150)");

static int mivr_mv = 4400;
module_param(mivr_mv, int, 0644);
MODULE_PARM_DESC(mivr_mv, "minimum input voltage, mV (default 4400)");

static int adc_en = 1;
module_param(adc_en, int, 0644);
MODULE_PARM_DESC(adc_en, "1 = enable/trigger the charger ADC even in dry_run (default 1)");

static int otg_mv = 5000;
module_param(otg_mv, int, 0644);
MODULE_PARM_DESC(otg_mv, "OTG boost output voltage, mV (default 5000)");

static int otg_ilim_ma = 1300;
module_param(otg_ilim_ma, int, 0644);
MODULE_PARM_DESC(otg_ilim_ma, "OTG boost current limit, mA (default 1300, vendor vbus-current)");

static int verbose;
module_param(verbose, int, 0644);
MODULE_PARM_DESC(verbose, "1 = log every poll, 0 = only state changes (default 0)");

/*
 * There is no working fuel gauge on this unit (the bq27z561 sits on the
 * dead i2c7), so the pack's design energy cannot be read either.  Report
 * an estimate instead of 0 Wh so upower has a scale for the percentage:
 * OPD2407 pack is about 9510 mAh at 3.87 V nominal = 36.8 Wh, rounded to
 * 37 Wh.  Only used for ENERGY_* properties, never for charging.
 */
static int design_uwh = 37000000;
module_param(design_uwh, int, 0644);
MODULE_PARM_DESC(design_uwh, "design energy in uWh shown to upower (default 37000000 = 37 Wh, estimate)");

/*
 * Battery model.  There is no fuel gauge on this unit (MM8013 on i2c7 is
 * not populated/does not answer), so capacity is estimated from the stock
 * OPD2407 OCV table plus a coulomb counter fed by the MT6375 IBAT ADC.
 *
 * qmax_mah is the usable charge of the stock profile (9479 mAh over the
 * 100 points); the market spec is 9510 mAh.  batt_temp_c picks/interpolates
 * the vendor's t0..t4 (50/25/10/0/-10 C) tables; 25 C is the indoor case
 * until a real pack NTC path exists.
 */
static int qmax_mah = 9510;
module_param(qmax_mah, int, 0644);
MODULE_PARM_DESC(qmax_mah, "usable battery charge used for SOC, mAh (default 9510)");

static int batt_temp_c = 25;
module_param(batt_temp_c, int, 0644);
MODULE_PARM_DESC(batt_temp_c, "battery temperature for the OCV table, C (default 25)");

/*
 * Time constant of the OCV -> coulomb-counter correction.  Long while the
 * pack is working (voltage is loaded and less trustworthy), short at rest.
 */
static int soc_tau_s = 900;
module_param(soc_tau_s, int, 0644);
MODULE_PARM_DESC(soc_tau_s, "OCV correction time constant while loaded, s (default 900)");

/*
 * Transport selection.  The bit-banged path is the one proven to reach
 * MT6375 on this unit; 0 keeps the plain i2c/regmap path.
 */
/*
 * The TCPC block inside MT6375 is a separate I2C slave; the charger is
 * 0x34, the Type-C port controller is 0x4e.  Same wire, same bit-bang
 * master, different address.
 */
static int tcpc_addr = 0x4e;
module_param(tcpc_addr, int, 0444);
MODULE_PARM_DESC(tcpc_addr, "MT6375 TCPC I2C address, 0 = disable (default 0x4e)");

/*
 * Kept so an older /etc/modprobe.d/opd-mt6375.conf (which sets
 * use_bitbang=0) still loads.  The MFD parent now owns the I2C transport,
 * so this has no effect.
 */
static int use_bitbang;
module_param(use_bitbang, int, 0444);
MODULE_PARM_DESC(use_bitbang, "deprecated, ignored: MFD owns the I2C bus");

/*
 * BC1.2 USB switch.  This is NOT an MT6375 register: it is the SoC USB2
 * PHY block, and BIT23 of USBPHYACR6 decides who owns D+/D-.  The vendor
 * mt6375_chg_set_usbsw() flips exactly this bit:
 *   1 = D+/D- routed to MT6375 for BC1.2 detection
 *   0 = D+/D- routed to the SoC USB controller
 * Leaving it at 1 in sink+host mode is why the dock's xHCI root hub has
 * no downstream devices.  Clearing it after probe mirrors the vendor
 * BC11_CLR step of its OTG path.
 */
#define MTK_USBPHYACR6_BC11	BIT(23)
#define PHY_MODE_BC11_SW_SET	1
#define PHY_MODE_BC11_SW_CLR	2

/*
 * Read-only view of the register the PHY API writes.  xsphy maps the USB2
 * COM bank at USBPHY_COM (0x300); USBPHYACR6 is +0x18 inside it, so the
 * absolute address is 0x11e40318.  The old module wrote 0x11e40018, which
 * is a different (unrelated) register - that is why its readback was
 * always zero.  Only reads happen here; writes go through phy_set_mode_ext().
 */
#define MTK_USB2_PHY_BASE	0x11e40000UL
#define MTK_USB2_PHY_SIZE	0x400
#define MTK_USBPHYACR6_ABS	0x318

/*
 * BC1.2 / data routing.  Keep the vendor default (MT6375 owns D+/D-) and
 * let the poll worker decide after the port type is known:
 *
 *   DCP  -> keep D+/D- on MT6375, nothing can enumerate anyway
 *   SDP/
 *   CDP  -> give D+/D- back to the SoC so ACM/gadget and xHCI still work
 *   OTG  -> always SoC (host data must never go through the charger)
 *
 * Clearing it unconditionally at probe (the old behaviour) made every
 * non-PD charger look like SDP, so a 5 V/2 A DCP still charged at 1 A.
 */
static int usbsw_auto_clear;
module_param(usbsw_auto_clear, int, 0644);
MODULE_PARM_DESC(usbsw_auto_clear,
		 "1 = force D+/D- to the SoC at probe (old dock workaround); 0 = let the BC1.2 result decide (default)");

/* ------------------------------------------------------------------ */
/* driver state                                                       */
/* ------------------------------------------------------------------ */

/* One primary charger on OPD2407. Votes outlive a platform rebind.
 * Writers hold primary_lock then chip->lock. OTG and refresh already
 * hold chip->lock when consulting the fast-charge vote.
 */
static DEFINE_MUTEX(mt6375_primary_lock);
static struct mt6375_chg *mt6375_primary;
static bool suspend_chg;
static bool fastchg_suspended;
static bool thermal_suspended;
static bool restore_chg;

enum mt6375_suspend_owner {
	MT6375_SUSPEND_MANUAL,
	MT6375_SUSPEND_FASTCHG,
	MT6375_SUSPEND_THERMAL,
};

struct mt6375_chg {
	struct device *dev;
	struct regmap *reg;
	struct phy *usb2_phy;
	struct power_supply *usb_psy;
	struct power_supply *ac_psy;
	struct power_supply *batt_psy;
	struct power_supply *tcpm_psy;	/* tcpm-source-psy-5-004e, if PD */
	int pd_aicr_ma;		/* AICR last programmed from the PD contract */
	int pd_ichg_ma;		/* ICHG last programmed for a 9 V contract */
	struct regulator_dev *vbus_rdev;	/* usb-otg-vbus, if DT has it */
	struct delayed_work poll_work;
	struct mutex lock;	/* serialises poll refresh vs OTG sequence */

	struct mutex dump_lock;	/* serialises tcpc_dump vs dummy teardown */
	struct mutex usbsw_lock;	/* serialises usbsw sysfs vs auto clear */

	bool otg_on;
	bool otg_fault_logged;	/* one-shot hardware OTG event log */
	bool usbsw_cleared;	/* true: D+/D- owned by SoC, false: MT6375 */

	/* BC1.2 window, completed by PMU fl_bc12_dn (0x1D3 bit7) */
	bool bc12_active;	/* detecting: charger owns D+/D- */
	bool bc12_settled;	/* a result (or timeout) was accepted */
	u8 bc12_hits;		/* consecutive SDP/CDP results (3 = accept) */
	u8 bc12_result;		/* accepted PORT_STAT, 0 = none */
	unsigned long bc12_deadline;
	unsigned long bc12_pending;	/* delayed BC1.2 start, 0 = none */
	unsigned long otg_grace;	/* ignore input-VBUS guard until then */
	u8 vbus_gone;			/* consecutive PWR_RDY=0 samples */

	bool otg_param_ok;
	u8 otg_param_vc;
	u8 otg_param_cc;
	bool applied_chg;	/* charger enabled at least once */
	u8 applied_type;	/* usb type the AICR was last set for */
	bool chg_suspended;	/* CHG_EN cleared on purpose (pump owns the battery) */
	bool tcpc_ok;		/* TCPC answered with the expected VID/PID */

	/* last snapshot */
	bool vbus;
	u8 dev_info;
	u8 ic_stat;
	u8 port_stat;
	u8 chg_top1;
	int vbus_ma;		/* AICR target for the current port type */
	int vbus_mv;
	int ibus_ma;
	int ibat_ma;		/* magnitude, as reported to userspace */
	int ibat_signed_ma;	/* + charging, - discharging */
	int ibat_filt_ma;	/* EMA used by the coulomb counter */
	int ibat_raw;		/* last raw IBAT ADC word, for diagnostics */
	int vbat_mv;
	bool cap_logged;	/* one-shot capacity estimate log */

	/* battery model: OCV table + coulomb count, no gauge present */
	bool cap_valid;
	s64 cap_uah;		/* remaining charge, uAh */
	s64 cap_soc;		/* filtered state of charge, 0..100000 */
	int cap_pct;		/* last reported integer percent */
	int cap_last_pct;	/* previous percent, for change detection */
	ktime_t cap_last;	/* time of the previous integration step */
	s64 cap_sync_ms;	/* accumulated time since the last OCV correction */

	/*
	 * MT6375 die (TEMPJC) temperature.  The pack NTC (TS/CH10) is not
	 * populated on this board, so this is the only real temperature the
	 * PMU exposes; it is the PMU/charger junction temperature, also used
	 * as a conservative battery-temperature estimate and for the charger
	 * thermal zone trips.
	 */
	int tjc_c;
	bool tjc_valid;
	struct thermal_zone_device *chg_tzd;
};

/* ------------------------------------------------------------------ */
/* GPIO bit-banged I2C transport                                      */
/*                                                                    */
/* Taken from the proven opd_batt module (work/battery/mm8013-bb.c,   */
/* chip=mt6375 path): same PIO/iocfg addresses, same pin/pull bits,   */
/* same open-drain sequence, same 100 kHz timing.  Only the address   */
/* is fixed at 0x34 and the bus state is per-module instead of global.*/
/* ------------------------------------------------------------------ */

#if 0 /* legacy direct GPIO transport; MT6375 MFD now owns the adapter */
#define PIO_BASE		0x10005000
#define PIO_MODE		0x300	/* 4 bits/pin, 8 pins per 0x10 */
#define PIO_DIR			0x000	/* 1 bit/pin: 1 = output */
#define PIO_DOUT		0x100
#define PIO_DIN			0x200

/* pull bits live in the pad's iocfg bank, not in the 0x10005000 block */
#define IOCFG_TM_BASE		0x11f20000	/* pio reg index 8: GPIO147/148 */
#define IOCFG_BM_BASE		0x11d40000	/* pio reg index 4: GPIO151/152 */
#define IOCFG_TM_PU_OFF		0xc0
#define IOCFG_BM_PU_OFF		0xd0
#define IOCFG_PD_OFF		0xa0

#define MT6375_SLAVE_ADDR	0x34
#define BB_RETRIES		3
#define BB_TIMEOUT_US		2000
#define BB_RECOVER_CLOCKS	9

struct bb_pin {
	unsigned int nr;
	void __iomem *iocfg;
	u32 pu_off, pd_off;
	u8 pu_bit, pd_bit;
	/* saved when the transport is taken over */
	u32 mode;
	bool out;
	bool dout;
	bool pu;
	bool pd;
	bool saved_pull;
};

struct bb_bus {
	struct bb_pin *scl;
	struct bb_pin *sda;
	int fault;		/* sticky SCL-rise timeout of the current xfer */
};

static struct bb_pin bb_scl, bb_sda;
static struct bb_bus bus = { .scl = &bb_scl, .sda = &bb_sda };
static void __iomem *pio;
static unsigned int half_ns = 5000;
static bool bb_up;

/* raw GPIO access */

static u32 pin_mode_get(unsigned int pin)
{
	return (readl(pio + PIO_MODE + (pin / 8) * 0x10) >> ((pin % 8) * 4)) & 0xf;
}

static void pin_mode_set(unsigned int pin, u32 mode)
{
	u32 off = PIO_MODE + (pin / 8) * 0x10;
	u32 v = readl(pio + off);

	v &= ~(0xfu << ((pin % 8) * 4));
	v |= (mode & 0xf) << ((pin % 8) * 4);
	writel(v, pio + off);
}

static bool pin_is_out(unsigned int pin)
{
	return !!(readl(pio + PIO_DIR + (pin / 32) * 0x10) & BIT(pin % 32));
}

static void pin_set_out(unsigned int pin, bool out)
{
	u32 off = PIO_DIR + (pin / 32) * 0x10;
	u32 v = readl(pio + off);

	if (out)
		v |= BIT(pin % 32);
	else
		v &= ~BIT(pin % 32);
	writel(v, pio + off);
}

static bool pin_dout_get(unsigned int pin)
{
	return !!(readl(pio + PIO_DOUT + (pin / 32) * 0x10) & BIT(pin % 32));
}

static void pin_dout_set(unsigned int pin, bool val)
{
	u32 off = PIO_DOUT + (pin / 32) * 0x10;
	u32 v = readl(pio + off);

	if (val)
		v |= BIT(pin % 32);
	else
		v &= ~BIT(pin % 32);
	writel(v, pio + off);
}

static int pin_din_get(unsigned int pin)
{
	return !!(readl(pio + PIO_DIN + (pin / 32) * 0x10) & BIT(pin % 32));
}

static bool pull_get(struct bb_pin *p, u32 off, u8 bit)
{
	if (!p->iocfg)
		return false;
	return !!(readl(p->iocfg + off) & BIT(bit));
}

static void pull_set(struct bb_pin *p, u32 off, u8 bit, bool on)
{
	u32 v;

	if (!p->iocfg)
		return;
	v = readl(p->iocfg + off);

	if (on)
		v |= BIT(bit);
	else
		v &= ~BIT(bit);
	writel(v, p->iocfg + off);
}

/* bit-banged I2C */

static void bb_delay(void)
{
	if (half_ns >= 1000)
		udelay(DIV_ROUND_UP(half_ns, 1000));
	else
		ndelay(half_ns);
}

/* release a line (input, pulled up by the pad + external resistors) */
static int line_release(struct bb_pin *p)
{
	int i;

	pin_set_out(p->nr, false);
	for (i = 0; i < BB_TIMEOUT_US; i++) {
		if (pin_din_get(p->nr))
			return 0;
		udelay(1);
	}
	return -ETIMEDOUT;
}

/* open drain low: drive 0 out of the pad */
static void line_low(struct bb_pin *p)
{
	pin_dout_set(p->nr, false);
	pin_set_out(p->nr, true);
}

static void scl_release(struct bb_bus *bus)
{
	if (bus->fault)
		return;
	if (line_release(bus->scl))
		bus->fault = -ETIMEDOUT;
}

static void scl_low(struct bb_bus *bus)
{
	line_low(bus->scl);
}

static void sda_release(struct bb_bus *bus)
{
	line_release(bus->sda);	/* SDA is only ours when driving low */
}

static void sda_low(struct bb_bus *bus)
{
	line_low(bus->sda);
}

static int sda_level(struct bb_bus *bus)
{
	return pin_din_get(bus->sda->nr);
}

/* nine clocks plus a fake STOP to free a slave that holds SDA low */
static void bus_recover(struct bb_bus *bus)
{
	int i;

	bus->fault = 0;
	sda_release(bus);
	if (sda_level(bus))
		return;

	pr_warn("SDA (GPIO%u) held low, clocking out %d pulses\n",
		bus->sda->nr, BB_RECOVER_CLOCKS);
	for (i = 0; i < BB_RECOVER_CLOCKS; i++) {
		scl_low(bus);
		bb_delay();
		scl_release(bus);
		bb_delay();
	}
	sda_low(bus);
	bb_delay();
	scl_release(bus);
	bb_delay();
	sda_release(bus);
	bb_delay();
}

static void bb_start(struct bb_bus *bus)
{
	sda_release(bus);
	scl_release(bus);
	bb_delay();
	sda_low(bus);
	bb_delay();
	scl_low(bus);
	bb_delay();
}

static void bb_stop(struct bb_bus *bus)
{
	sda_low(bus);
	bb_delay();
	scl_release(bus);
	bb_delay();
	sda_release(bus);
	bb_delay();
}

static void bb_repstart(struct bb_bus *bus)
{
	sda_release(bus);
	bb_delay();
	scl_release(bus);
	bb_delay();
	bb_start(bus);
}

/* 0 = ACK from the slave, -ENXIO = NACK, -ETIMEDOUT = SCL stuck low */
static int bb_write(struct bb_bus *bus, u8 byte)
{
	int i, ack;

	for (i = 7; i >= 0; i--) {
		if ((byte >> i) & 1)
			sda_release(bus);
		else
			sda_low(bus);
		bb_delay();
		scl_release(bus);
		if (bus->fault)
			return bus->fault;
		bb_delay();
		scl_low(bus);
	}
	sda_release(bus);
	bb_delay();
	scl_release(bus);
	if (bus->fault)
		return bus->fault;
	bb_delay();
	ack = sda_level(bus);
	scl_low(bus);
	bb_delay();

	return ack ? -ENXIO : 0;
}

/* nack != 0: master NACKs, i.e. last byte of a read */
static u8 bb_read(struct bb_bus *bus, int nack)
{
	u8 byte = 0;
	int i;

	sda_release(bus);
	for (i = 7; i >= 0; i--) {
		bb_delay();
		scl_release(bus);
		if (bus->fault)
			return byte;
		bb_delay();
		if (sda_level(bus))
			byte |= BIT(i);
		scl_low(bus);
	}
	if (nack)
		sda_release(bus);
	else
		sda_low(bus);
	bb_delay();
	scl_release(bus);
	bb_delay();
	scl_low(bus);
	sda_release(bus);
	bb_delay();

	return byte;
}

/* read n bytes from one register; raw[0] is the first byte on the wire */
static int bb_reg_read(u8 addr, u8 r, u8 *raw, int n, int *stage)
{
	int ret, i;

	bus.fault = 0;
	*stage = 0;

	bb_start(&bus);
	*stage = 1;			/* address + W */
	ret = bb_write(&bus, (addr << 1) | 0);
	if (ret)
		goto out;
	*stage = 2;			/* register */
	ret = bb_write(&bus, r);
	if (ret)
		goto out;
	*stage = 3;			/* repeated start + address + R */
	bb_repstart(&bus);
	ret = bb_write(&bus, (addr << 1) | 1);
	if (ret)
		goto out;
	*stage = 4;			/* data */
	for (i = 0; i < n; i++)
		raw[i] = bb_read(&bus, i == n - 1);
	if (bus.fault) {
		ret = bus.fault;
		goto out;
	}
	ret = 0;
out:
	bb_stop(&bus);
	return ret;
}

/* write one 8-bit register */
static int bb_reg_write(u8 addr, u8 r, u8 val, int *stage)
{
	int ret;

	bus.fault = 0;
	*stage = 0;

	bb_start(&bus);
	*stage = 1;
	ret = bb_write(&bus, (addr << 1) | 0);
	if (ret)
		goto out;
	*stage = 2;
	ret = bb_write(&bus, r);
	if (ret)
		goto out;
	*stage = 4;
	ret = bb_write(&bus, val);
	if (ret)
		goto out;
	ret = 0;
out:
	bb_stop(&bus);
	return ret;
}

static const char *stage_name(int stage)
{
	switch (stage) {
	case 1: return "address+W";
	case 2: return "register";
	case 3: return "address+R";
	case 4: return "data";
	default: return "start";
	}
}

static void dump_lines(const char *why)
{
	int scl = pin_din_get(bus.scl->nr);
	int sda = pin_din_get(bus.sda->nr);

	pr_info("%s: SCL gpio%u mode=%u dir=%s dout=%u din=%d PU=%u PD=%u\n",
		why, bus.scl->nr, pin_mode_get(bus.scl->nr),
		pin_is_out(bus.scl->nr) ? "out" : "in",
		pin_dout_get(bus.scl->nr), scl,
		pull_get(bus.scl, bus.scl->pu_off, bus.scl->pu_bit),
		pull_get(bus.scl, bus.scl->pd_off, bus.scl->pd_bit));
	pr_info("%s: SDA gpio%u mode=%u dir=%s dout=%u din=%d PU=%u PD=%u\n",
		why, bus.sda->nr, pin_mode_get(bus.sda->nr),
		pin_is_out(bus.sda->nr) ? "out" : "in",
		pin_dout_get(bus.sda->nr), sda,
		pull_get(bus.sda, bus.sda->pu_off, bus.sda->pu_bit),
		pull_get(bus.sda, bus.sda->pd_off, bus.sda->pd_bit));
	pr_info("%s: lines SCL=%d SDA=%d\n", why, scl, sda);
}

static int bb_readn_addr(u8 addr, u8 reg, u8 *raw, int n)
{
	int attempt, stage = 0, ret = -EIO;

	for (attempt = 1; attempt <= BB_RETRIES; attempt++) {
		ret = bb_reg_read(addr, reg, raw, n, &stage);
		if (!ret)
			return 0;
		pr_warn_ratelimited("slave 0x%02x reg 0x%02x read attempt %d/%d failed at %s: %d\n",
				    addr, reg, attempt, BB_RETRIES,
				    stage_name(stage), ret);
		if (ret == -ENXIO)
			pr_warn_ratelimited("no ACK from 0x%02x (NACK)\n", addr);
		if (attempt == BB_RETRIES)
			dump_lines("bus state");
		bus_recover(&bus);
		mdelay(2);
	}
	return ret;
}

static int bb_read8_addr(u8 addr, u8 reg, u8 *val)
{
	u8 raw = 0;
	int ret;

	ret = bb_readn_addr(addr, reg, &raw, 1);
	if (!ret)
		*val = raw;
	return ret;
}

static int bb_write8_addr(u8 addr, u8 reg, u8 val)
{
	int attempt, stage = 0, ret = -EIO;

	for (attempt = 1; attempt <= BB_RETRIES; attempt++) {
		ret = bb_reg_write(addr, reg, val, &stage);
		if (!ret)
			return 0;
		pr_warn_ratelimited("slave 0x%02x reg 0x%02x <- 0x%02x attempt %d/%d failed at %s: %d\n",
				    addr, reg, val, attempt, BB_RETRIES,
				    stage_name(stage), ret);
		bus_recover(&bus);
		mdelay(2);
	}
	return ret;
}

static int mt6375_bb_read8(u8 reg, u8 *val)
{
	return bb_read8_addr(MT6375_SLAVE_ADDR, reg, val);
}

static int mt6375_bb_write8(u8 reg, u8 val)
{
	return bb_write8_addr(MT6375_SLAVE_ADDR, reg, val);
}

/* pin handling: snapshot before taking over, restore on remove */

static void pin_snapshot(struct bb_pin *p)
{
	p->mode = pin_mode_get(p->nr);
	p->out = pin_is_out(p->nr);
	p->dout = pin_dout_get(p->nr);
	if (p->iocfg) {
		p->pu = pull_get(p, p->pu_off, p->pu_bit);
		p->pd = pull_get(p, p->pd_off, p->pd_bit);
		p->saved_pull = true;
	}
}

static void pin_restore(struct bb_pin *p)
{
	pin_dout_set(p->nr, p->dout);
	pin_set_out(p->nr, p->out);
	pin_mode_set(p->nr, p->mode);
	if (p->iocfg && p->saved_pull) {
		pull_set(p, p->pu_off, p->pu_bit, p->pu);
		pull_set(p, p->pd_off, p->pd_bit, p->pd);
	}
}

static void pin_show(const char *tag, const struct bb_pin *p)
{
	pr_info("%s gpio%u mode=%u dir=%s dout=%u din=%d%s\n", tag, p->nr,
		pin_mode_get(p->nr), pin_is_out(p->nr) ? "out" : "in",
		pin_dout_get(p->nr), pin_din_get(p->nr),
		p->iocfg ? "" : " (no iocfg)");
}

/* put both pads into open-drain GPIO mode with the internal pull-up on */
static void pins_take(void)
{
	pin_mode_set(bb_scl.nr, 0);
	pin_mode_set(bb_sda.nr, 0);
	pin_dout_set(bb_scl.nr, true);
	pin_dout_set(bb_sda.nr, true);
	pin_set_out(bb_scl.nr, false);		/* released */
	pin_set_out(bb_sda.nr, false);
	if (bb_scl.iocfg) {
		pull_set(&bb_scl, bb_scl.pu_off, bb_scl.pu_bit, true);
		pull_set(&bb_scl, bb_scl.pd_off, bb_scl.pd_bit, false);
	}
	if (bb_sda.iocfg) {
		pull_set(&bb_sda, bb_sda.pu_off, bb_sda.pu_bit, true);
		pull_set(&bb_sda, bb_sda.pd_off, bb_sda.pd_bit, false);
	}
}

/* prove that the pad really drives its line */
static bool pad_wiggle(struct bb_pin *p, int *low, int *high)
{
	pin_dout_set(p->nr, false);
	pin_set_out(p->nr, true);
	udelay(20);
	*low = pin_din_get(p->nr);
	pin_set_out(p->nr, false);
	udelay(50);
	*high = pin_din_get(p->nr);

	return (*low == 0 && *high == 1);
}

/* iocfg bank and pull bits for a pin (vendor pinctrl-mt6897 tables) */
static int bb_pin_cfg(struct bb_pin *p, unsigned int nr)
{
	p->nr = nr;
	p->pd_off = IOCFG_PD_OFF;

	switch (nr) {
	case 147:	/* i2c5 SCL */
		p->iocfg = ioremap(IOCFG_TM_BASE, 0x1000);
		p->pu_off = IOCFG_TM_PU_OFF;
		p->pu_bit = 12;
		p->pd_bit = 12;
		break;
	case 148:	/* i2c5 SDA */
		p->iocfg = ioremap(IOCFG_TM_BASE, 0x1000);
		p->pu_off = IOCFG_TM_PU_OFF;
		p->pu_bit = 13;
		p->pd_bit = 13;
		break;
	case 151:	/* i2c7 SCL */
		p->iocfg = ioremap(IOCFG_BM_BASE, 0x1000);
		p->pu_off = IOCFG_BM_PU_OFF;
		p->pu_bit = 28;
		p->pd_bit = 28;
		break;
	case 152:	/* i2c7 SDA */
		p->iocfg = ioremap(IOCFG_BM_BASE, 0x1000);
		p->pu_off = IOCFG_BM_PU_OFF;
		p->pu_bit = 31;
		p->pd_bit = 31;
		break;
	default:
		pr_warn("gpio%u: no known iocfg pull bits, pins may float\n", nr);
		p->iocfg = NULL;
		return 0;
	}

	if (!p->iocfg) {
		pr_warn("iocfg map for gpio%u failed, pull bits untouched\n", nr);
		return -ENOMEM;
	}
	return 0;
}

static int mt6375_bb_init(struct device *dev)
{
	int ret;

	if (bus_hz < 1000 || bus_hz > 1000000) {
		dev_warn(dev, "bus_hz=%u out of range, using 100000\n", bus_hz);
		bus_hz = 100000;
	}
	half_ns = DIV_ROUND_UP(500000000u, bus_hz);

	pio = ioremap(PIO_BASE, 0x1000);
	if (!pio)
		return -ENOMEM;

	ret = bb_pin_cfg(&bb_scl, scl_gpio);
	if (ret)
		goto err_pio;
	ret = bb_pin_cfg(&bb_sda, sda_gpio);
	if (ret)
		goto err_scl;

	pin_snapshot(&bb_scl);
	pin_snapshot(&bb_sda);
	pin_show("before: SCL", &bb_scl);
	pin_show("before: SDA", &bb_sda);

	pins_take();
	usleep_range(1000, 2000);
	pin_show("taken:  SCL", &bb_scl);
	pin_show("taken:  SDA", &bb_sda);

	if (!pin_din_get(bb_scl.nr) && !pin_din_get(bb_sda.nr))
		dev_warn(dev, "both lines low before the first transfer (no pull-up?)\n");

	{
		int lo = -1, hi = -1;

		if (pad_wiggle(&bb_scl, &lo, &hi))
			dev_info(dev, "pad self-test SCL: low=%d high=%d -> drives\n",
				 lo, hi);
		else
			dev_warn(dev, "pad self-test SCL: low=%d high=%d -> NOT driving\n",
				 lo, hi);
		lo = hi = -1;
		if (pad_wiggle(&bb_sda, &lo, &hi))
			dev_info(dev, "pad self-test SDA: low=%d high=%d -> drives\n",
				 lo, hi);
		else
			dev_warn(dev, "pad self-test SDA: low=%d high=%d -> NOT driving\n",
				 lo, hi);
	}

	bus_recover(&bus);
	usleep_range(500, 1000);
	bb_up = true;
	return 0;

err_scl:
	if (bb_scl.iocfg)
		iounmap(bb_scl.iocfg);
	bb_scl.iocfg = NULL;
err_pio:
	iounmap(pio);
	pio = NULL;
	return ret;
}

static void mt6375_bb_exit(void *data)
{
	if (!bb_up)
		return;

	pin_restore(&bb_scl);
	pin_restore(&bb_sda);
	pin_show("restored: SCL", &bb_scl);
	pin_show("restored: SDA", &bb_sda);
	bb_up = false;

	if (bb_sda.iocfg) {
		iounmap(bb_sda.iocfg);
		bb_sda.iocfg = NULL;
	}
	if (bb_scl.iocfg) {
		iounmap(bb_scl.iocfg);
		bb_scl.iocfg = NULL;
	}
	iounmap(pio);
	pio = NULL;
}
#endif

/* ------------------------------------------------------------------ */
/* register access - one doorway for both transports                  */
/* ------------------------------------------------------------------ */

static int mt6375_read8(struct mt6375_chg *chip, u8 reg, u8 *val)
{
	unsigned int v;
	int ret = regmap_read(chip->reg, MT6375_PMU_REG(reg), &v);
	if (ret)
		return ret;
	*val = v & 0xff;
	return 0;
}

static int mt6375_write8(struct mt6375_chg *chip, u8 reg, u8 val)
{
	return regmap_write(chip->reg, MT6375_PMU_REG(reg), val);
}

static int mt6375_update_bits(struct mt6375_chg *chip, u8 reg, u8 mask, u8 val)
{
	u8 old;
	int ret;

	ret = mt6375_read8(chip, reg, &old);
	if (ret)
		return ret;
	return mt6375_write8(chip, reg, (old & ~mask) | (val & mask));
}

/* ------------------------------------------------------------------ */
/* TCPC access (slave 0x4e, 8-bit registers)                          */
/* ------------------------------------------------------------------ */

static int tcpc_read8(struct regmap *map, u8 reg, u8 *val)
{
	unsigned int v;
	int ret;

	ret = regmap_read(map, MT6375_TCPC_BANK | reg, &v);
	if (!ret)
		*val = v;
	return ret;
}

/* TCPCI multi-byte registers are little endian: first byte = LSB */
static int tcpc_read16(struct regmap *map, u8 reg, u16 *val)
{
	u8 raw[2] = { 0, 0 };
	int ret;

	ret = regmap_raw_read(map, MT6375_TCPC_BANK | reg, raw, sizeof(raw));
	if (ret)
		return ret;
	*val = raw[0] | (raw[1] << 8);
	return 0;
}

static const char *tcpc_cc_name(u8 cc)
{
	switch (cc & 3) {
	case TCPC_CC_RA:	return "Ra";
	case TCPC_CC_RP:	return "Rp";
	case TCPC_CC_RD:	return "Rd";
	default:		return "Open";
	}
}

static const char *tcpc_role_name(u8 role)
{
	u8 cc1 = role & 3, cc2 = (role >> 2) & 3;

	if (cc1 == TCPC_CC_RP && cc2 == TCPC_CC_RP)
		return "source";
	if (cc1 == TCPC_CC_RD || cc2 == TCPC_CC_RD)
		return "sink";
	return "open";
}

/*
 * Probe-time TCPC report.  Read only, and a missing or unexpected TCPC
 * must never fail probe: the charger works fine without a dock.
 */
static void mt6375_tcpc_probe(struct mt6375_chg *chip)
{
	struct device *dev = chip->dev;
	u16 vid = 0, pid = 0, sw;
	u8 role = 0, cc = 0, pwr = 0;
	int ret;

	chip->tcpc_ok = false;
	ret = tcpc_read16(chip->reg, TCPC_REG_VID, &vid);
	if (ret) {
		dev_warn(dev, "tcpc: no answer on TCPC bank (%d)\n", ret);
		return;
	}
	if (tcpc_read16(chip->reg, TCPC_REG_PID, &pid))
		pid = 0xffff;
	tcpc_read8(chip->reg, TCPC_REG_ROLE_CTRL, &role);
	tcpc_read8(chip->reg, TCPC_REG_CC_STATUS, &cc);
	tcpc_read8(chip->reg, TCPC_REG_POWER_STATUS, &pwr);

	dev_info(dev,
		 "tcpc: VID=0x%04x PID=0x%04x ROLE_CTRL=0x%02x CC_STATUS=0x%02x POWER_STATUS=0x%02x\n",
		 vid, pid, role, cc, pwr);

	if (vid != TCPC_VID_EXPECT || pid != TCPC_PID_EXPECT) {
		sw = (u16)((vid >> 8) | (vid << 8));
		if (sw == TCPC_VID_EXPECT) {
			dev_warn(dev,
				 "tcpc: VID/PID look byte-swapped (VID 0x%04x -> 0x%04x), proceeding\n",
				 vid, sw);
		} else {
			dev_warn(dev,
				 "tcpc: unexpected IDs (want VID=0x%04x PID=0x%04x), not touching the TCPC\n",
				 TCPC_VID_EXPECT, TCPC_PID_EXPECT);
			return;
		}
	}
	chip->tcpc_ok = true;
	dev_info(dev, "tcpc: CC1=%s CC2=%s -> role=%s\n",
		 tcpc_cc_name(role), tcpc_cc_name(role >> 2),
		 tcpc_role_name(role));

	dev_info(dev, "tcpc: configuration owned by tcpci child\n");
}

/* raw register value -> mA / mV, integer math only */
static int mt6375_vbus_mv(int raw)
{
	return DIV_ROUND_CLOSEST(raw * 6250, 1000);
}

static int mt6375_vbat_mv(int raw)
{
	return DIV_ROUND_CLOSEST(raw * 1250, 1000);
}

static int mt6375_ibus_ma(int raw)
{
	return DIV_ROUND_CLOSEST(raw * 2500, 1000);
}

/*
 * ADC: enable, one-shot trigger, wait, read big-endian 16 bit result.
 * Two single-byte reads are used instead of a block read so this works
 * on any adapter; the register pair is latched by the chip.
 */
static int mt6375_adc_read(struct mt6375_chg *chip, u8 chan, int *raw)
{
	u8 hi, lo;
	int ret, tries;

	ret = mt6375_update_bits(chip, MT6375_REG_ADC_CFG1, BIT(7), BIT(7));
	if (ret)
		return ret;

	ret = mt6375_write8(chip, MT6375_REG_ADC_CFG3, chan << 4);
	if (ret)
		return ret;

	/* conversion takes >= 4.4 ms per the vendor driver; wait 5 ms */
	usleep_range(5000, 7000);
	for (tries = 0; tries < 20; tries++) {
		ret = mt6375_read8(chip, MT6375_REG_ADC_CFG3, &hi);
		if (ret)
			return ret;
		if ((hi & 0xf0) == 0)
			break;
		usleep_range(1000, 2000);
	}
	if (tries == 20)
		return -ETIMEDOUT;

	ret = mt6375_read8(chip, MT6375_REG_ADC_BASE + (chan - 1) * 2, &hi);
	if (ret)
		return ret;
	ret = mt6375_read8(chip, MT6375_REG_ADC_BASE + (chan - 1) * 2 + 1, &lo);
	if (ret)
		return ret;

	*raw = (hi << 8) | lo;
	return 0;
}

static int mt6375_adc_mv(struct mt6375_chg *chip, u8 chan, int *mv)
{
	int raw, ret;

	ret = mt6375_adc_read(chip, chan, &raw);
	if (ret)
		return ret;

	switch (chan) {
	case MT6375_ADC_CH_VBUS:
		*mv = mt6375_vbus_mv(raw);
		break;
	case MT6375_ADC_CH_VBAT:
		*mv = mt6375_vbat_mv(raw);
		break;
	default:
		return -EINVAL;
	}

	if (verbose > 1)
		dev_info(chip->dev, "adc chan %u raw %d -> %d mV\n", chan, raw, *mv);
	return 0;
}

static int mt6375_adc_ma(struct mt6375_chg *chip, u8 chan, int *ma)
{
	int raw, ret;

	ret = mt6375_adc_read(chip, chan, &raw);
	if (ret)
		return ret;
	*ma = mt6375_ibus_ma(raw);
	if (verbose > 1)
		dev_info(chip->dev, "adc chan %u raw %d -> %d mA\n", chan, raw, *ma);
	return 0;
}

/*
 * TEMPJC (ADC CH 8) is the MT6375 die/junction temperature, not the pack.
 * The pack NTC (TS, CH 10) is not populated on this board (TS sits at
 * VREFTS with no divider current), so this is the only real temperature
 * the PMU exposes.  Observed slope is 1 degC/code (28 -> 31 C over a
 * 3-minute 8-core burn); the -56 offset is calibrated against idle ~=
 * room temperature, so absolute accuracy is +/- a few degrees.
 */
#define MT6375_TEMPJC_OFFSET	56

static int mt6375_adc_tjc_c(struct mt6375_chg *chip, int *c)
{
	int raw, ret;

	ret = mt6375_adc_read(chip, MT6375_ADC_CH_TEMPJC, &raw);
	if (ret)
		return ret;
	*c = raw - MT6375_TEMPJC_OFFSET;
	if (verbose > 1)
		dev_info(chip->dev, "adc TEMPJC raw %d -> %d C\n", raw, *c);
	return 0;
}

/*
 * Battery temperature estimate: the pack NTC (TS/CH10) is not populated,
 * so TEMPJC is the only real sensor.  Use the PMU die temperature as a
 * conservative pack estimate (the charger die runs at or above the pack).
 * batt_temp_c stays the fallback until the first sample and the OCV-table
 * calibration point.
 */
static int mt6375_batt_temp_est_c(const struct mt6375_chg *chip)
{
	if (!chip->tjc_valid)
		return batt_temp_c;
	return clamp(chip->tjc_c, -20, 100);
}

/* PORT_STAT -> power_supply usb type
 *
 * This board reports 6/7/8 (measured: PORT_STAT=6 on a PC SDP), while the
 * vendor 6.1 table uses 8..15.  Both codings are accepted; 8 is a DCP here
 * and "Apple 10 W" there, and both are charger-class results.
 */
static enum power_supply_usb_type mt6375_usb_type(u8 port_stat)
{
	switch (port_stat & 0x0f) {
	case 6:
		return POWER_SUPPLY_USB_TYPE_SDP;
	case 7:
		return POWER_SUPPLY_USB_TYPE_CDP;
	case 8:
		return POWER_SUPPLY_USB_TYPE_DCP;
	case 13:
		/* seen on this board; vendor 6.1 table calls 13 SDP */
		return POWER_SUPPLY_USB_TYPE_SDP;
	case 14:
		return POWER_SUPPLY_USB_TYPE_CDP;
	case 15:
		return POWER_SUPPLY_USB_TYPE_DCP;
	case 9:		/* Samsung */
	case 10:	/* Apple 5 W */
	case 11:	/* Apple 12 W */
	case 12:	/* unknown TA: vendor reports it as DCP too */
		return POWER_SUPPLY_USB_TYPE_DCP;
	default:
		return POWER_SUPPLY_USB_TYPE_UNKNOWN;
	}
}

static const char *mt6375_port_stat_name(u8 port_stat)
{
	switch (port_stat & 0x0f) {
	case 0:
		return "No Info";
	case 6:
	case 13:
		return "SDP";
	case 7:
	case 14:
		return "CDP";
	case 8:
	case 15:
		return "DCP";
	case 9:
		return "Samsung";
	case 10:
		return "Apple 5W";
	case 11:
		return "Apple 12W";
	case 12:
		return "Unknown TA";
	default:
		return "unknown";
	}
}

/* SDP/CDP are ambiguous at low speed; vendor retests them three times. */
static bool mt6375_port_stat_needs_retest(u8 port_stat)
{
	switch (port_stat & 0x0f) {
	case 6:
	case 7:
	case 13:
	case 14:
		return true;
	default:
		return false;
	}
}



static bool mt6375_type_is_dcp(enum power_supply_usb_type t)
{
	return t == POWER_SUPPLY_USB_TYPE_DCP || t == POWER_SUPPLY_USB_TYPE_CDP;
}

static bool mt6375_is_charging(struct mt6375_chg *chip)
{
	switch (chip->ic_stat) {
	case MT6375_IC_TRICKLE:
	case MT6375_IC_PRE:
	case MT6375_IC_FAST:
	case MT6375_IC_EOC:
	case MT6375_IC_BKGND:
		return !!(chip->chg_top1 & BIT(0));
	default:
		return false;
	}
}

static int mt6375_status(struct mt6375_chg *chip)
{
	if (!chip->vbus || chip->otg_on)
		return POWER_SUPPLY_STATUS_DISCHARGING;

	if (chip->ic_stat == MT6375_IC_EOC || chip->ic_stat == MT6375_IC_DONE)
		return POWER_SUPPLY_STATUS_FULL;

	if (mt6375_is_charging(chip)) {
		/*
		 * The IBAT ADC only measures current into the battery.  A
		 * running FAST state with ~0 mA means the input cannot cover
		 * the system and the pack is supplementing it, not charging.
		 */
		if (chip->ibat_filt_ma >= 20)
			return POWER_SUPPLY_STATUS_CHARGING;
	}

	return POWER_SUPPLY_STATUS_NOT_CHARGING;
}

/* ------------------------------------------------------------------ */
/* register value encoding                                            */
/* ------------------------------------------------------------------ */

static u8 mt6375_aicr_code(int ma)
{
	int code = 2 + DIV_ROUND_UP(ma - 100, 25);

	return clamp(code, 2, 127);
}

static u8 mt6375_ichg_code(int ma)
{
	int code = 6 + DIV_ROUND_UP(ma - 300, 50);

	return clamp(code, 6, 63);
}

static u8 mt6375_vchg_code(int mv)
{
	int code = DIV_ROUND_UP(mv - 3900, 10);

	return clamp(code, 0, 127);
}

static u8 mt6375_mivr_code(int mv)
{
	int code = DIV_ROUND_UP(mv - 3900, 100);

	return clamp(code, 0, 127);
}

static u8 mt6375_eoc_code(int ma)
{
	int code = 1 + DIV_ROUND_UP(ma - 100, 50);

	return clamp(code, 1, 15);
}

static u8 mt6375_otg_v_code(int mv)
{
	int code = 20 + DIV_ROUND_UP(mv - 4850, 25);

	/* vendor F_OTG_CV range is 4850..5500 mV = code 20..46 */
	return clamp(code, 20, 46) & 0x3f;
}

static u8 mt6375_otg_c_code(int ma)
{
	static const int steps[] = { 500, 700, 1100, 1300, 1800, 2100, 2400 };
	int i;

	for (i = 0; i < ARRAY_SIZE(steps); i++)
		if (ma <= steps[i])
			return i;
	return ARRAY_SIZE(steps) - 1;
}

/* ------------------------------------------------------------------ */
/* charger programming (never called with dry_run)                    */
/* ------------------------------------------------------------------ */

static int mt6375_program_charger(struct mt6375_chg *chip)
{
	u8 ichg = mt6375_ichg_code(ichg_ma);
	u8 vchg = mt6375_vchg_code(cv_mv);
	u8 mivr = mt6375_mivr_code(mivr_mv);
	u8 eoc = mt6375_eoc_code(ieoc_ma);
	int ret;

	/* Never touch CHG_EN/BUCK_EN while the same power stage is boosting. */
	if (chip->otg_on) {
		dev_warn_ratelimited(chip->dev,
				     "charger: skip programming while OTG is on\n");
		return 0;
	}

	dev_info(chip->dev,
		 "charger: ICHG %d mA (0x%02x), VCHG %d mV (0x%02x), MIVR %d mV (0x%02x), IEOC %d mA (0x%02x)\n",
		 ichg_ma, ichg, cv_mv, vchg, mivr_mv, mivr, ieoc_ma, eoc);

	ret = mt6375_update_bits(chip, MT6375_REG_ICHG, 0x3f, ichg);
	if (ret)
		return ret;
	ret = mt6375_update_bits(chip, MT6375_REG_VCHG, 0x7f, vchg);
	if (ret)
		return ret;
	ret = mt6375_update_bits(chip, MT6375_REG_MIVR, 0x7f, mivr);
	if (ret)
		return ret;
	/* IEOC[7:4], TE (bit 1) kept at 0, EOC_RST (bit 0) left alone */
	ret = mt6375_update_bits(chip, MT6375_REG_EOC, 0xfe, eoc << 4);
	if (ret)
		return ret;
	/* watchdog off: EN = 0 */
	ret = mt6375_update_bits(chip, MT6375_REG_WDT, BIT(3), 0);
	if (ret)
		return ret;
	/* BUCK_EN | CHG_EN.  BUCK_EN stays on while suspended so VSYS keeps
	 * being fed from VBUS; only the battery path is closed.
	 */
	ret = mt6375_update_bits(chip, MT6375_REG_TOP1, BIT(0) | BIT(1),
				 chip->chg_suspended ? BIT(1) : (BIT(0) | BIT(1)));
	if (ret)
		return ret;

	chip->applied_chg = true;
	return 0;
}

static int mt6375_program_aicr(struct mt6375_chg *chip, int ma)
{
	u8 code = mt6375_aicr_code(ma);
	int ret;

	ret = mt6375_update_bits(chip, MT6375_REG_AICR, 0x7f, code);
	if (ret) {
		dev_err(chip->dev, "AICR write failed: %d\n", ret);
		return ret;
	}
	dev_info(chip->dev, "AICR %d mA (code 0x%02x)\n", ma, code);
	return 0;
}

/*
 * PD input negotiation lives in tcpm; the charger only has to follow the
 * resulting contract.  tcpm exposes it as tcpm-source-psy-<i2c>-<addr>:
 *
 *   ONLINE      > 0 while charging from the partner
 *   VOLTAGE_NOW   the negotiated voltage (uV)
 *   CURRENT_MAX   the negotiated current (uA)
 *
 * BC1.2 gives at most 1.5 A and cannot see a PD contract at all, so this
 * runs after the port-type AICR update and overrides it.  Without the
 * override a 9 V/2 A contract still charges at the SDP limit.
 */
static int mt6375_tcpm_psy_match(struct power_supply *psy, void *data)
{
	struct mt6375_chg *chip = data;

	if (!strncmp(psy->desc->name, "tcpm-source-psy-", 16)) {
		chip->tcpm_psy = psy;
		return 1;
	}
	return 0;
}

/*
 * tcpm switches POWER_SUPPLY_USB_TYPE to PD_PPS (or PD_SPR_AVS /
 * PD_PPS_SPR_AVS) as soon as the *source* offers PPS or SPR AVS, whatever
 * the negotiated PDO is.  Those are all negotiated PD contracts; matching
 * only POWER_SUPPLY_USB_TYPE_PD made every PPS-capable charger look like a
 * legacy one: BC1.2 ran on it (taking D+/D- away from the SoC, which kills
 * USB2 behind a dock) and AICR ended at aicr_dcp, above the negotiated
 * current.
 */
static bool mt6375_psy_type_is_pd(int type)
{
	switch (type) {
	case POWER_SUPPLY_USB_TYPE_PD:
	case POWER_SUPPLY_USB_TYPE_PD_PPS:
	case POWER_SUPPLY_USB_TYPE_PD_SPR_AVS:
	case POWER_SUPPLY_USB_TYPE_PD_PPS_SPR_AVS:
		return true;
	default:
		return false;
	}
}

static void mt6375_follow_pd(struct mt6375_chg *chip)
{
	union power_supply_propval online = {}, uv = {}, ua = {}, ut = {};
	struct power_supply *psy = chip->tcpm_psy;
	int aicr, ichg;
	u8 code;

	if (!psy) {
		power_supply_for_each_psy(chip, mt6375_tcpm_psy_match);
		psy = chip->tcpm_psy;
		if (!psy)
			return;
	}

	if (power_supply_get_property(psy, POWER_SUPPLY_PROP_ONLINE, &online) ||
	    power_supply_get_property(psy, POWER_SUPPLY_PROP_VOLTAGE_NOW, &uv) ||
	    power_supply_get_property(psy, POWER_SUPPLY_PROP_CURRENT_MAX, &ua) ||
	    power_supply_get_property(psy, POWER_SUPPLY_PROP_USB_TYPE, &ut))
		return;

	/*
	 * A Type-C 1.5 A/3 A source also reports ONLINE + CURRENT_MAX, but
	 * there is no negotiated contract.  Raising AICR from it re-ignited
	 * the 5 V input collapse behind this dock, so only a real PD
	 * contract may override the attach guard.
	 */
	if (online.intval <= 0 || ua.intval <= 0 ||
	    !mt6375_psy_type_is_pd(ut.intval)) {
		if (chip->pd_ichg_ma && chip->pd_ichg_ma != ichg_ma) {
			code = mt6375_ichg_code(ichg_ma);
			if (!mt6375_update_bits(chip, MT6375_REG_ICHG, 0x3f,
						code))
				chip->pd_ichg_ma = ichg_ma;
		}
		if (chip->pd_aicr_ma) {
			/* Contract gone: drop back to the attach guard. */
			chip->pd_aicr_ma = 0;
			chip->applied_type = 0xff;
			mt6375_program_aicr(chip,
					    min(aicr_boot,
						MT6375_AICR_ATTACH_GUARD));
		}
		return;
	}

	/* MT6375 F_IAICR is 100..3225 mA in 25 mA steps. */
	aicr = clamp(ua.intval / 1000, 500, 3225);
	/*
	 * Keep the battery current conservative on 5 V (the input budget is
	 * shared with the running system); 9 V has enough headroom for the
	 * full charge rate the gauge-less pack can take safely here.
	 */
	ichg = uv.intval >= 9000000 ? 2500 : ichg_ma;

	if (aicr != chip->pd_aicr_ma) {
		if (mt6375_program_aicr(chip, aicr))
			return;
		chip->pd_aicr_ma = aicr;
	}

	if (ichg != chip->pd_ichg_ma) {
		code = mt6375_ichg_code(ichg);
		if (mt6375_update_bits(chip, MT6375_REG_ICHG, 0x3f, code))
			return;
		chip->pd_ichg_ma = ichg;
		dev_info(chip->dev,
			 "PD contract: %d mV / %d mA, ICHG %d mA\n",
			 uv.intval / 1000, aicr, ichg);
	}
}

/*
 * A PD contract means the charger side is a negotiated source (a dock or
 * a PD charger), not a legacy BC1.2 charger.  Such a port is also the USB
 * data partner: D+/D- must stay with the SoC or USB2 dies behind a dock.
 */
static bool mt6375_pd_contract(struct mt6375_chg *chip)
{
	union power_supply_propval type = {};

	if (!chip->tcpm_psy) {
		power_supply_for_each_psy(chip, mt6375_tcpm_psy_match);
		if (!chip->tcpm_psy)
			return false;
	}

	/*
	 * POWER_SUPPLY_PROP_USB_TYPE is PD only once a real contract exists.
	 * ONLINE + CURRENT_MAX is not usable: while we source (OTG boost up)
	 * CURRENT_MAX is our own advertised current, so that test is always
	 * true and every dock attach looked like a PD contract.
	 */
	if (power_supply_get_property(chip->tcpm_psy,
				      POWER_SUPPLY_PROP_USB_TYPE, &type))
		return false;

	return mt6375_psy_type_is_pd(type.intval);
}

/*
 * Vendor parity (mediatek,bypss-typec-sink + extcon-mtk-usb): BC1.2 may
 * only run while the port really is a sink.  When we are the source (our
 * own OTG boost feeds the dock) the D+/D- lines carry a live USB link and
 * handing them to the PMU for three seconds tears the tree down.
 */
static bool mt6375_port_is_sink(void)
{
	struct tcpm_port *port = mt6375_tcpm_port();

	return port && tcpm_pwr_role_is_sink(port);
}

/* ------------------------------------------------------------------ */
/* OTG boost - hidden mode sequence                                   */
/* ------------------------------------------------------------------ */

static int mt6375_otg_wr(struct mt6375_chg *chip, u8 reg, u8 val,
			 const char *what)
{
	int ret = mt6375_write8(chip, reg, val);

	dev_dbg(chip->dev, "otg: %s 0x%02x = 0x%02x -> %d\n", what, reg, val, ret);
	return ret;
}

static int mt6375_otg_upd(struct mt6375_chg *chip, u8 reg, u8 mask, u8 val,
			  const char *what)
{
	int ret = mt6375_update_bits(chip, reg, mask, val);

	dev_dbg(chip->dev, "otg: %s 0x%02x[0x%02x] = 0x%02x -> %d\n",
		what, reg, mask, val, ret);
	return ret;
}

/*
 * VBUS limits the vendor applies from DT at probe time
 * (mt6897.dts: vbus-ov = <14500>, otg-lbp = <2800>).  Applied once during
 * probe so a 9 V PD contract stays inside the input OVP window, and
 * re-asserted before each slow-path boost programming so a charger reset
 * cannot lose them.
 */
static int mt6375_apply_vbus_limits(struct mt6375_chg *chip)
{
	int ret;

	/* TOP2[1:0] = 3 -> 14.5 V input OVP */
	ret = mt6375_update_bits(chip, MT6375_REG_TOP2, GENMASK(1, 0), 0x3);
	if (ret)
		return ret;
	/* OTG_LBP[3:0] = 5 -> 2.8 V battery low-voltage protection */
	return mt6375_update_bits(chip, MT6375_REG_OTG_LBP, GENMASK(3, 0), 5);
}

/* Slow path: only when the voltage/current configuration changes. */
static int mt6375_otg_program_params(struct mt6375_chg *chip)
{
	u8 vc = mt6375_otg_v_code(otg_mv);
	u8 cc = mt6375_otg_c_code(otg_ilim_ma);
	int ret;

	ret = mt6375_apply_vbus_limits(chip);
	if (ret)
		return ret;
	ret = mt6375_otg_wr(chip, MT6375_REG_HIDDEN, MT6375_HIDDEN_UNLOCK, "unlock");
	if (ret)
		goto relock;
	ret = mt6375_otg_upd(chip, MT6375_REG_TOP2, GENMASK(7, 6), 0, "clk");
	if (ret)
		goto relock;
	ret = mt6375_otg_upd(chip, MT6375_REG_DUMY0, GENMASK(1, 0), 0x3, "comp_clamp");
	if (ret)
		goto relock;
	ret = mt6375_otg_upd(chip, MT6375_REG_HD_BUCK5, GENMASK(7, 6), 0xc0, "buck_rampoft");
	if (ret)
		goto relock;
	ret = mt6375_otg_upd(chip, MT6375_REG_VSYS, BIT(7), 0, "bleed");
relock:
	/* vendor leaves hidden mode before touching OTG_EN */
	if (mt6375_otg_wr(chip, MT6375_REG_HIDDEN, 0, "relock") && !ret)
		ret = -EIO;
	if (ret)
		return ret;

	/* masked writes keep the undocumented trim/OCP bits intact */
	ret = mt6375_otg_upd(chip, MT6375_REG_OTG_V, GENMASK(5, 0), vc,
			     "vbus voltage");
	if (ret)
		return ret;
	ret = mt6375_otg_upd(chip, MT6375_REG_OTG_C, GENMASK(2, 0), cc,
			     "current limit");
	if (ret)
		return ret;

	chip->otg_param_ok = true;
	chip->otg_param_vc = vc;
	chip->otg_param_cc = cc;
	return 0;
}

static int mt6375_otg_enable(struct mt6375_chg *chip)
{
	u8 vc = mt6375_otg_v_code(otg_mv);
	u8 cc = mt6375_otg_c_code(otg_ilim_ma);
	u8 top1 = 0;
	int ret;

	dev_info(chip->dev, "otg: enabling, %d mV (code %u), limit %d mA (code %u)\n",
		 otg_mv, vc, otg_ilim_ma, cc);

	if (!chip->otg_param_ok || chip->otg_param_vc != vc ||
	    chip->otg_param_cc != cc) {
		ret = mt6375_otg_program_params(chip);
		if (ret)
			return ret;
	}

	/* Hot path: one read + one write, so VBUS reaches vSafe5V quickly. */
	ret = mt6375_read8(chip, MT6375_REG_TOP1, &top1);
	if (ret)
		return ret;
	ret = mt6375_write8(chip, MT6375_REG_TOP1, top1 | BIT(2));
	if (!ret) {
		chip->otg_on = true;
		chip->otg_fault_logged = false;
		/*
		 * The boost now drives VBUS itself.  Whatever VBUS/attach
		 * state was cached from the previous sink session is stale;
		 * leaving it set made the "input VBUS while OTG on" guard
		 * kill the boost immediately after a sink -> source flip and
		 * left the dock unpowered.  Re-sample from scratch.
		 */
		chip->vbus = false;
		chip->vbus_gone = 0;
		chip->otg_grace = jiffies + msecs_to_jiffies(1500);
	}
	return ret;
}

static int mt6375_otg_disable(struct mt6375_chg *chip)
{
	int ret, ret2;

	dev_info(chip->dev, "otg: disabling\n");

	/* disable() undoes what program_params() wrote, so force a redo. */
	chip->otg_param_ok = false;

	ret = mt6375_otg_wr(chip, MT6375_REG_HIDDEN, MT6375_HIDDEN_UNLOCK, "unlock");
	if (ret)
		goto relock;
	ret = mt6375_otg_upd(chip, MT6375_REG_TOP1, BIT(2), 0, "OTG_EN off");
	if (ret)
		goto relock;
	/* vendor buck[] values: rampoft=1, clamp=0, clk=1, bleed disabled */
	ret = mt6375_otg_upd(chip, MT6375_REG_HD_BUCK5, GENMASK(7, 6), 0x40,
			     "buck_rampoft off");
	if (ret)
		goto relock;
	ret = mt6375_otg_upd(chip, MT6375_REG_DUMY0, GENMASK(1, 0), 0, "comp_clamp off");
	if (ret)
		goto relock;
	ret = mt6375_otg_upd(chip, MT6375_REG_TOP2, GENMASK(7, 6), 0x40, "clk off");
	if (ret)
		goto relock;
	ret = mt6375_otg_upd(chip, MT6375_REG_VSYS, BIT(7), BIT(7), "bleed off");
relock:
	ret2 = mt6375_otg_wr(chip, MT6375_REG_HIDDEN, 0, "relock");
	chip->otg_on = false;
	return ret ? ret : ret2;
}

/*
 * 0x1D3: bit0 FL_OTG_FAULT, bit1 FL_OTG_BAT_LBP, bit2 FL_OTG_CC.
 * The vendor never requests these IRQs, so these event bits are the only
 * hardware-side evidence of OCP / battery-low / boost fault.
 */
static void mt6375_otg_fault_log(struct mt6375_chg *chip)
{
	u8 evt;
	int ret;

	ret = mt6375_read8(chip, MT6375_REG_CHG_IRQ3, &evt);
	if (ret || !(evt & (BIT(0) | BIT(1) | BIT(2))))
		return;

	dev_warn(chip->dev,
		 "otg: hw event 0x1D3=0x%02x%s%s%s top1=0x%02x ic_stat=%u vbus=%dmV\n",
		 evt,
		 evt & BIT(0) ? " OTG_FAULT" : "",
		 evt & BIT(1) ? " OTG_BAT_LBP" : "",
		 evt & BIT(2) ? " OTG_CC(limit)" : "",
		 chip->chg_top1, chip->ic_stat, chip->vbus_mv);
	mt6375_write8(chip, MT6375_REG_CHG_IRQ3, evt & (BIT(0) | BIT(1) | BIT(2)));
}

/* OTG is only allowed with no VBUS present; caller holds chip->lock */
static int __mt6375_otg_set(struct mt6375_chg *chip, bool on)
{
	u8 pwr;
	int ret;

	if (!on && !chip->otg_on)
		return 0;
	if (on && chip->otg_on)
		return 0;
	if (on && fastchg_suspended)
		return -EBUSY;

	if (on) {
		ret = mt6375_read8(chip, MT6375_REG_PWR_RDY, &pwr);
		if (ret)
			return ret;
		if (pwr & BIT(0)) {
			dev_warn(chip->dev, "otg: VBUS present, refusing to enable\n");
			return -EBUSY;
		}
		/*
		 * CC/role ownership belongs to tcpm/tcpci.  The vendor OTG
		 * path never writes ROLE_CTRL either; doing it here used to
		 * turn Rp into Rd at the same instant VBUS dropped, which a
		 * dock sees as a full detach.
		 */
		ret = mt6375_otg_enable(chip);
	} else {
		ret = mt6375_otg_disable(chip);
	}

	return ret;
}

/* sysfs/diagnostic entry: honours dry_run, takes the shared lock */
static int mt6375_otg_set(struct mt6375_chg *chip, bool on)
{
	int ret;

	if (dry_run)
		return -EPERM;

	mutex_lock(&chip->lock);
	ret = __mt6375_otg_set(chip, on);
	mutex_unlock(&chip->lock);

	return ret;
}

/* ------------------------------------------------------------------ */
/* usb-otg-vbus regulator                                             */
/*                                                                    */
/* The TCPC glue (tcpci_mt6375) asks for this supply through          */
/* tcpci_data.set_vbus when tcpm wants to source VBUS.  It shares     */
/* chip->lock with otg_switch, but deliberately ignores dry_run: this */
/* is the functional path, not a diagnostic one.                      */
/* ------------------------------------------------------------------ */

static int mt6375_vbus_reg_enable(struct regulator_dev *rdev)
{
	struct mt6375_chg *chip = rdev_get_drvdata(rdev);
	int ret;

	mutex_lock(&chip->lock);
	ret = __mt6375_otg_set(chip, true);
	mutex_unlock(&chip->lock);

	if (ret)
		dev_err(chip->dev,
			"usb-otg-vbus: enable failed (%d), VBUS stays off\n", ret);
	else
		dev_info(chip->dev, "usb-otg-vbus: enabled, %d mV\n", otg_mv);

	return ret;
}

static int mt6375_vbus_reg_disable(struct regulator_dev *rdev)
{
	struct mt6375_chg *chip = rdev_get_drvdata(rdev);
	int ret;

	mutex_lock(&chip->lock);
	ret = __mt6375_otg_set(chip, false);
	mutex_unlock(&chip->lock);

	if (ret)
		dev_err(chip->dev, "usb-otg-vbus: disable failed: %d\n", ret);
	else
		dev_info(chip->dev, "usb-otg-vbus: disabled\n");

	return ret;
}

static int mt6375_vbus_reg_is_enabled(struct regulator_dev *rdev)
{
	struct mt6375_chg *chip = rdev_get_drvdata(rdev);

	return chip->otg_on;
}

/*
 * DT carries regulator-min/max-microvolt, so the core sets apply_uV and
 * reads the current voltage at registration.  Without this it fails with
 * -EINVAL and the regulator never appears (tcpc's vbus-supply then defers).
 * The boost output is fixed by mt6375_otg_v_code(otg_mv), 5000 mV default.
 */
static int mt6375_vbus_reg_get_voltage(struct regulator_dev *rdev)
{
	return 5000000;
}

static const struct regulator_ops mt6375_vbus_reg_ops = {
	.enable = mt6375_vbus_reg_enable,
	.disable = mt6375_vbus_reg_disable,
	.is_enabled = mt6375_vbus_reg_is_enabled,
	.get_voltage = mt6375_vbus_reg_get_voltage,
};

static const struct regulator_desc mt6375_vbus_reg_desc = {
	.name = "usb-otg-vbus",
	.of_match = of_match_ptr("otg-vbus"),
	.type = REGULATOR_VOLTAGE,
	.owner = THIS_MODULE,
	.min_uV = 4850000,
	/* 7.3.4 has no max_uV: DT gives 4850-5000 mV, fixed_uV is the readback */
	.fixed_uV = 5000000,
	.n_voltages = 1,
	.ops = &mt6375_vbus_reg_ops,
};

/* Never fatal: charging must keep working on a DT without the node. */
static void mt6375_register_vbus_regulator(struct mt6375_chg *chip)
{
	struct regulator_config cfg = {};
	struct device_node *np;
	int ret;

	np = of_get_child_by_name(chip->dev->of_node, "otg-vbus");
	if (!np) {
		dev_warn(chip->dev,
			 "no otg-vbus node, usb-otg-vbus not registered\n");
		return;
	}

	cfg.dev = chip->dev;
	cfg.driver_data = chip;
	cfg.of_node = np;

	chip->vbus_rdev = devm_regulator_register(chip->dev,
						  &mt6375_vbus_reg_desc, &cfg);
	of_node_put(np);
	if (IS_ERR(chip->vbus_rdev)) {
		ret = PTR_ERR(chip->vbus_rdev);
		chip->vbus_rdev = NULL;
		dev_err(chip->dev, "usb-otg-vbus register failed: %d\n", ret);
		return;
	}

	dev_info(chip->dev,
		 "usb-otg-vbus registered: %d-%d mV, %d mA limit\n",
		 4850, 5000, otg_ilim_ma);
}

static ssize_t otg_switch_show(struct device *dev, struct device_attribute *attr,
			       char *buf)
{
	struct mt6375_chg *chip = dev_get_drvdata(dev);

	return sysfs_emit(buf, "%d\n", chip->otg_on ? 1 : 0);
}

static ssize_t otg_switch_store(struct device *dev, struct device_attribute *attr,
				const char *buf, size_t count)
{
	struct mt6375_chg *chip = dev_get_drvdata(dev);
	bool on;
	int ret;

	if (dry_run)
		return -EPERM;

	ret = kstrtobool(buf, &on);
	if (ret)
		return ret;

	ret = mt6375_otg_set(chip, on);
	if (ret)
		return ret;
	return count;
}
static DEVICE_ATTR_RW(otg_switch);

static ssize_t tcpc_role_show(struct device *dev, struct device_attribute *attr,
			      char *buf)
{
	struct mt6375_chg *chip = dev_get_drvdata(dev);
	u8 role;
	int ret;

	if (!chip->tcpc_ok)
		return -ENODEV;
	ret = tcpc_read8(chip->reg, TCPC_REG_ROLE_CTRL, &role);
	if (ret)
		return ret;
	return sysfs_emit(buf, "%s\n", tcpc_role_name(role));
}

static DEVICE_ATTR_RO(tcpc_role);

/*
 * tcpc_dump - read-only TCPCI snapshot of slave 0x4e.
 *
 * tcpm/tcpci owns that slave and may be filling the regmap cache, so this
 * path deliberately bypasses regmap and issues raw i2c_transfer() reads on
 * the adapter (I2C_FUNC_I2C only, no smbus).  Nothing is ever written.
 */
static int tcpc_dump_xfer(struct mt6375_chg *chip, u8 reg, u8 *data, u16 len)
{
	return regmap_raw_read(chip->reg, MT6375_TCPC_BANK | reg, data, len);
}

static ssize_t tcpc_dump_show(struct device *dev, struct device_attribute *attr,
			      char *buf)
{
	static const struct {
		u8 reg;
		const char *name;
	} reg16[] = {
		{ TCPC_REG_VID,		"VID" },
		{ TCPC_REG_PID,		"PID" },
		{ TCPC_REG_ALERT,	"ALERT" },
		{ TCPC_REG_ALERT_MASK,	"ALERT_MASK" },
	};
	static const struct {
		u8 reg;
		const char *name;
	} reg8[] = {
		{ TCPC_REG_POWER_STATUS_MASK,	"POWER_STATUS_MASK" },
		{ TCPC_REG_FAULT_MASK,		"FAULT_MASK" },
		{ TCPC_REG_EXT_MASK,		"EXT_MASK" },
		{ TCPC_REG_TCPC_CTRL,		"TCPC_CTRL" },
		{ TCPC_REG_ROLE_CTRL,		"ROLE_CTRL" },
		{ TCPC_REG_POWER_CTRL,		"POWER_CTRL" },
		{ TCPC_REG_CC_STATUS,		"CC_STATUS" },
		{ TCPC_REG_POWER_STATUS,	"POWER_STATUS" },
		{ TCPC_REG_FAULT_STATUS,	"FAULT_STATUS" },
		{ TCPC_REG_EXT_STATUS,		"EXT_STATUS" },
		{ TCPC_REG_COMMAND,		"COMMAND" },
		{ TCPC_REG_MTST1,		"MTST1" },
	};
	struct mt6375_chg *chip = dev_get_drvdata(dev);
	u8 raw[TCPC_REG_PRIV_LEN];
	unsigned int n = 0;
	int i, ret;

	mutex_lock(&chip->dump_lock);

	n += sysfs_emit_at(buf, n, "tcpc_dump addr=0x%02x shared-regmap\n",
			   tcpc_addr);

	for (i = 0; i < ARRAY_SIZE(reg16); i++) {
		u8 b[2];
		u16 v;

		ret = tcpc_dump_xfer(chip, reg16[i].reg, b, 2);
		if (ret) {
			n += sysfs_emit_at(buf, n, "0x%02x err=%d (%s)\n",
					   reg16[i].reg, ret, reg16[i].name);
			continue;
		}
		v = b[0] | (b[1] << 8);
		n += sysfs_emit_at(buf, n, "0x%02x=0x%04x (%s)\n",
				   reg16[i].reg, v, reg16[i].name);
	}

	for (i = 0; i < ARRAY_SIZE(reg8); i++) {
		u8 v = 0;

		ret = tcpc_dump_xfer(chip, reg8[i].reg, &v, 1);
		if (ret) {
			n += sysfs_emit_at(buf, n, "0x%02x err=%d (%s)\n",
					   reg8[i].reg, ret, reg8[i].name);
			continue;
		}
		n += sysfs_emit_at(buf, n, "0x%02x=0x%02x (%s)\n",
				   reg8[i].reg, v, reg8[i].name);
	}

	ret = tcpc_dump_xfer(chip, TCPC_REG_PRIV_BASE, raw, TCPC_REG_PRIV_LEN);
	if (ret) {
		n += sysfs_emit_at(buf, n, "0x%02x..0x%02x err=%d (private)\n",
				   TCPC_REG_PRIV_BASE,
				   TCPC_REG_PRIV_BASE + TCPC_REG_PRIV_LEN - 1,
				   ret);
	} else {
		n += sysfs_emit_at(buf, n, "0x%02x..0x%02x:",
				   TCPC_REG_PRIV_BASE,
				   TCPC_REG_PRIV_BASE + TCPC_REG_PRIV_LEN - 1);
		for (i = 0; i < TCPC_REG_PRIV_LEN; i++)
			n += sysfs_emit_at(buf, n, " %02x", raw[i]);
		n += sysfs_emit_at(buf, n, "\n");
	}

	mutex_unlock(&chip->dump_lock);
	return n;
}
static DEVICE_ATTR_RO(tcpc_dump);

/* ------------------------------------------------------------------ */
/* usbsw: SoC USB2 PHY USBPHYACR6 BIT23 (BC1.2 switch)                */
/* ------------------------------------------------------------------ */

static int mt6375_usbsw_read(struct mt6375_chg *chip, u32 *val)
{
	void __iomem *base;
	int ret = 0;

	if (!chip->usb2_phy)
		return -ENODEV;

	base = ioremap(MTK_USB2_PHY_BASE, MTK_USB2_PHY_SIZE);
	if (!base) {
		dev_warn_ratelimited(chip->dev,
				     "usbsw: ioremap(0x%08lx) failed\n",
				     MTK_USB2_PHY_BASE);
		return -ENOMEM;
	}
	*val = readl(base + MTK_USBPHYACR6_ABS);
	iounmap(base);
	return ret;
}

/* clear = true: BIT23=0 (D+/D- to SoC), false: BIT23=1 (BC1.2) */
static int mt6375_usbsw_apply(struct mt6375_chg *chip, bool clear,
			      u32 *before, u32 *after)
{
	int mode = clear ? PHY_MODE_BC11_SW_CLR : PHY_MODE_BC11_SW_SET;
	int ret;

	if (!chip->usb2_phy)
		return -ENODEV;

	if (mt6375_usbsw_read(chip, before))
		*before = 0;

	ret = phy_set_mode_ext(chip->usb2_phy, PHY_MODE_USB_DEVICE, mode);
	if (ret)
		return ret;

	/* A successful PHY call alone does not establish D+/D- ownership. */
	ret = mt6375_usbsw_read(chip, after);
	if (ret)
		return ret;
	return clear == !(*after & MTK_USBPHYACR6_BC11) ? 0 : -EIO;
}

static ssize_t usbsw_clear_show(struct device *dev,
				struct device_attribute *attr, char *buf)
{
	struct mt6375_chg *chip = dev_get_drvdata(dev);
	u32 val = 0;
	int ret;

	mutex_lock(&chip->usbsw_lock);
	ret = mt6375_usbsw_read(chip, &val);
	mutex_unlock(&chip->usbsw_lock);
	if (ret)
		return ret;

	return sysfs_emit(buf, "usbsw USBPHYACR6=0x%08x bit23=%d\n",
			  val, !!(val & MTK_USBPHYACR6_BC11));
}

static ssize_t usbsw_clear_store(struct device *dev,
				 struct device_attribute *attr,
				 const char *buf, size_t count)
{
	struct mt6375_chg *chip = dev_get_drvdata(dev);
	u32 before = 0, after = 0;
	bool clear;
	int ret;

	ret = kstrtobool(buf, &clear);
	if (ret)
		return ret;

	guard(mutex)(&chip->lock);
	if (!clear && fastchg_suspended)
		return -EBUSY;
	mutex_lock(&chip->usbsw_lock);
	ret = mt6375_usbsw_apply(chip, clear, &before, &after);
	if (!ret)
		chip->usbsw_cleared = clear;
	mutex_unlock(&chip->usbsw_lock);
	if (ret)
		return ret;

	dev_info(chip->dev, "usbsw: 0x%08x -> 0x%08x\n", before, after);
	return count;
}
static DEVICE_ATTR_RW(usbsw_clear);

/* probe-time equivalent of the vendor OTG path's BC11_CLR */
static void mt6375_usbsw_auto(struct mt6375_chg *chip)
{
	u32 before = 0, after = 0;
	int ret;

	mutex_lock(&chip->usbsw_lock);
	ret = mt6375_usbsw_apply(chip, true, &before, &after);
	mutex_unlock(&chip->usbsw_lock);
	if (ret)
		return;

	chip->usbsw_cleared = true;
	dev_info(chip->dev,
		 "usbsw: auto clear USBPHYACR6 0x%08x -> 0x%08x (bit23=%d)\n",
		 before, after, !!(after & MTK_USBPHYACR6_BC11));
}

/* Move D+/D- only when the hardware owner actually differs. */
static int mt6375_usbsw_set(struct mt6375_chg *chip, bool clear,
			    const char *why)
{
	u32 before = 0, after = 0;
	int ret;

	/*
	 * The PHY driver clears BC11 on u2_phy_instance_init(), so the cached
	 * value is not trustworthy.  Read the register and let reality decide
	 * whether a transition is needed.
	 */
	ret = mt6375_usbsw_read(chip, &before);
	if (ret)
		return ret;
	chip->usbsw_cleared = !(before & MTK_USBPHYACR6_BC11);
	if (clear == chip->usbsw_cleared)
		return 0;

	mutex_lock(&chip->usbsw_lock);
	ret = mt6375_usbsw_apply(chip, clear, &before, &after);
	if (!ret)
		chip->usbsw_cleared = clear;
	mutex_unlock(&chip->usbsw_lock);

	if (ret)
		return ret;

	dev_info(chip->dev,
		 "usbsw: %s owns D+/D- (0x%08x -> 0x%08x) %s\n",
		 clear ? "SoC" : "MT6375", before, after, why);
	return 0;
}

/* ------------------------------------------------------------------ */
/* BC1.2 completion - PMU fl_bc12_dn, vendor flow                     */
/*                                                                    */
/* The PMU latches fl_bc12_dn (CHG IRQ 31 -> 0x1D3 bit 7) when its    */
/* analog detection finished; PORT_STAT has no meaning before that    */
/* edge.  A fixed 800 ms timer (as in r75) freezes slow partners into */
/* whatever PORT_STAT held at the deadline, so completion is now the  */
/* edge itself, with a 3 s safety timeout.                            */
/*                                                                    */
/*  - BC12_EN needs a real 0 -> 1 write; a 1 -> 1 write does not      */
/*    restart the analog block, so the window opens with 0, a 20 ms   */
/*    settle and then 1.                                              */
/*  - SDP/CDP must be seen MT6375_BC12_RETRY_CNT times in a row; each */
/*    retest is a fresh BC12_EN 1 -> 0 -> 1 (vendor :1626-1633).      */
/*  - DCP/Apple/Samsung settle on the first result.                   */
/*  - D+/D- stay on the PMU for the whole window and are handed back  */
/*    to the SoC only after a non-charger result settled.             */
/* ------------------------------------------------------------------ */

/* Avoid taking D+/D- for BC1.2 on an already boosted rail. A poll's
 * cached VBUS can lag the grant, so also gate detection on pump ownership.
 */
static bool mt6375_vbus_boosted(struct mt6375_chg *chip)
{
	return chip->vbus_mv > 6000;
}

static void mt6375_bc12_start(struct mt6375_chg *chip, const char *why)
{
	u8 irq = 0;

	/*
	 * Stop any previous run first: the PMU only restarts when it sees
	 * the enable bit fall to 0.
	 */
	mt6375_update_bits(chip, MT6375_REG_BC12_FUNC, MT6375_BC12_EN, 0);
	mt6375_usbsw_set(chip, false, why);

	/* Detection is off, so any latched fl_bc12_dn is stale: ack it now
	 * instead of mistaking it for this run's completion edge. */
	if (!mt6375_read8(chip, MT6375_REG_CHG_IRQ3, &irq) &&
	    (irq & MT6375_FL_BC12_DN))
		mt6375_write8(chip, MT6375_REG_CHG_IRQ3, MT6375_FL_BC12_DN);

	msleep(MT6375_BC12_RESTART_MS);
	mt6375_update_bits(chip, MT6375_REG_BC12_FUNC,
			   MT6375_BC12_EN, MT6375_BC12_EN);

	chip->bc12_active = true;
	chip->bc12_hits = 0;
	chip->bc12_result = 0;
	chip->bc12_deadline = jiffies +
			      msecs_to_jiffies(MT6375_BC12_TIMEOUT_MS);

	dev_info(chip->dev,
		 "bc12: start, %d ms window (0x1D3=0x%02x port_stat=%u) %s\n",
		 MT6375_BC12_TIMEOUT_MS, irq, chip->port_stat, why);
}

/*
 * One poll step inside the window.
 *   1 = a result is ready in *ps, 0 = still waiting, <0 = bus error.
 * caller holds chip->lock.
 */
static int mt6375_bc12_poll(struct mt6375_chg *chip, u8 *ps)
{
	bool expired = time_after(jiffies, chip->bc12_deadline);
	u8 irq = 0, stat = 0;
	int ret;

	ret = mt6375_read8(chip, MT6375_REG_CHG_IRQ3, &irq);
	if (ret)
		return ret;

	if (!(irq & MT6375_FL_BC12_DN)) {
		if (!expired)
			return 0;
		/* No completion edge: report what PORT_STAT says, but say so
		 * loudly - this is the evidence that the mapped bit is wrong
		 * or that the analog block never ran. */
		ret = mt6375_read8(chip, MT6375_REG_PORT_STAT, &stat);
		if (ret)
			return ret;
		dev_warn(chip->dev,
			 "bc12: timeout after %d ms without fl_bc12_dn (0x1D3=0x%02x port_stat=%u/%s)\n",
			 MT6375_BC12_TIMEOUT_MS, irq, stat & 0x0f,
			 mt6375_port_stat_name(stat));
		*ps = stat & 0x0f;
		return 1;
	}

	/* W1C: write only bit7 so the OTG event bits are left latched. */
	ret = mt6375_write8(chip, MT6375_REG_CHG_IRQ3, MT6375_FL_BC12_DN);
	if (ret)
		return ret;
	ret = mt6375_read8(chip, MT6375_REG_PORT_STAT, &stat);
	if (ret)
		return ret;
	stat &= 0x0f;

	if (!stat) {
		/* Edge without a result (NOINFO): keep waiting for another
		 * edge or the deadline. */
		if (!expired)
			return 0;
		dev_warn(chip->dev,
			 "bc12: timeout with no port info (0x1D3=0x%02x)\n", irq);
		*ps = 0;
		return 1;
	}

	if (mt6375_port_stat_needs_retest(stat) &&
	    ++chip->bc12_hits < MT6375_BC12_RETRY_CNT) {
		dev_info(chip->dev,
			 "bc12: %s on try %u/%u, restarting detection\n",
			 mt6375_port_stat_name(stat), chip->bc12_hits,
			 MT6375_BC12_RETRY_CNT);
		mt6375_update_bits(chip, MT6375_REG_BC12_FUNC,
				   MT6375_BC12_EN, 0);
		msleep(MT6375_BC12_RESTART_MS);
		mt6375_update_bits(chip, MT6375_REG_BC12_FUNC,
				   MT6375_BC12_EN, MT6375_BC12_EN);
		chip->bc12_deadline = jiffies +
				      msecs_to_jiffies(MT6375_BC12_TIMEOUT_MS);
		return 0;
	}

	*ps = stat;
	return 1;
}

/* caller holds chip->lock; ps = accepted PORT_STAT (0 = unknown) */
static void mt6375_bc12_settle(struct mt6375_chg *chip, u8 ps)
{
	/* Vendor disables BC1.2 once the type is known; leaving it on keeps
	 * the analog block driving D+/D- behind the SoC's back. */
	mt6375_update_bits(chip, MT6375_REG_BC12_FUNC, MT6375_BC12_EN, 0);

	chip->bc12_active = false;
	chip->bc12_result = ps;
	chip->bc12_settled = true;

	/*
	 * Hand D+/D- back to the SoC unconditionally.
	 *
	 * "A DCP result means no data partner, so the PMU may keep the
	 * lines" is wrong on this dock: it passes the charger's BC1.2
	 * signature straight through while it still carries the USB2 link.
	 * With the PMU owning bit23 the xHCI root port sits in RxDetect and
	 * the whole dock (hub, mouse, keyboard) is invisible - measured
	 * 2026-11-24, port01/port02 both 0x0a0002a0 Link=RxDetect while
	 * BC1.2 reported a charger and AICR sat at 3 A.
	 *
	 * AICR does not depend on the lines afterwards: the accepted type
	 * is latched in chip->bc12_result and mt6375_refresh() keeps using
	 * it when the PMU drops PORT_STAT back to 0.
	 */
	mt6375_usbsw_set(chip, true, ps ? "BC1.2 done" : "BC1.2 timeout");

	dev_info(chip->dev,
		 "bc12: settled %s (%u) after %u SDP/CDP tries, BC12_EN=0, SoC owns D+/D-\n",
		 mt6375_port_stat_name(ps), ps, chip->bc12_hits);
}

/*
 * Runtime AICR override.  Useful to force a discharge while VBUS/data stay
 * up (set it below the system load): the battery has to cover the rest and
 * the estimator's discharge path becomes observable.
 */
static ssize_t aicr_ma_show(struct device *dev,
			    struct device_attribute *attr, char *buf)
{
	struct mt6375_chg *chip = dev_get_drvdata(dev);

	return sysfs_emit(buf, "%d\n", chip->vbus_ma);
}

static ssize_t aicr_ma_store(struct device *dev,
			     struct device_attribute *attr,
			     const char *buf, size_t count)
{
	struct mt6375_chg *chip = dev_get_drvdata(dev);
	int val, ret;

	/*
	 * aicr_ma is a diagnostic override, not a functional path: it must obey
	 * the same dry_run promise as otg_switch (module_param_desc says "never
	 * write charger/OTG registers").  Without this guard a real system
	 * running dry_run=0 exposes an unguarded input-current write to any
	 * process that can open the sysfs node.
	 */
	if (dry_run)
		return -EPERM;

	if (kstrtoint(buf, 10, &val))
		return -EINVAL;
	val = clamp(val, 100, 3000);

	mutex_lock(&chip->lock);
	ret = mt6375_program_aicr(chip, val);
	if (!ret)
		chip->vbus_ma = val;
	mutex_unlock(&chip->lock);
	return ret ? ret : count;
}
static DEVICE_ATTR_RW(aicr_ma);

static struct attribute *mt6375_attrs[] = {
	&dev_attr_otg_switch.attr,
	&dev_attr_tcpc_role.attr,
	&dev_attr_tcpc_dump.attr,
	&dev_attr_usbsw_clear.attr,
	&dev_attr_aicr_ma.attr,
	NULL,
};
static const struct attribute_group mt6375_attr_group = {
	.attrs = mt6375_attrs,
};

/* ------------------------------------------------------------------ */
/* power_supply                                                       */
/* ------------------------------------------------------------------ */

/*
 * Battery model: stock OPD2407 OCV table + a coulomb counter fed by the
 * MT6375 IBAT ADC.
 *
 * There is no fuel gauge on this board.  The previous estimate used a
 * generic 4.2 V Li-ion curve (4.00 V -> 84 %, 4.25 V -> 100 %), but this
 * pack is a 4.45 V high-voltage cell: the stock DT profile has 4.467 V at
 * 100 % and only ~64 % at 4.00 V.  That table alone over-reported by ~20
 * points and could never reach a real full charge.
 *
 * The vendor's t0..t4 (50/25/10/0/-10 C) tables from fragment@36 are
 * embedded in opd-mt6375-zcv.h.  Between table points we interpolate the
 * used charge; between temperature tables we interpolate SOC.  The table's
 * third column is the pack resistance at that point, used to remove the
 * I*R drop from VBAT before the lookup.
 *
 * The result is a coulomb counter that integrates IBAT, slowly pulled back
 * towards the OCV estimate (fast when the pack is at rest), with hard
 * anchors at charge termination and at the low-voltage end.
 */
struct mt6375_zcv_table {
	int temp_c;
	const struct opd_zcv_point *points;
	int num;
};

static const struct mt6375_zcv_table mt6375_zcv_tables[] = {
	OPD_ZCV_TABLES
};

static int mt6375_zcv_qmax(const struct mt6375_zcv_table *t)
{
	return t->points[t->num - 1].used_mah;
}

/* interpolate "used mAh" (counted down from full) at an OCV */
static int mt6375_zcv_used_at_ocv(const struct mt6375_zcv_table *t, int ocv_mv)
{
	const struct opd_zcv_point *p0, *p1;
	int i;

	if (ocv_mv >= t->points[0].ocv_mv)
		return 0;
	if (ocv_mv <= t->points[t->num - 1].ocv_mv)
		return mt6375_zcv_qmax(t);

	for (i = 1; i < t->num; i++) {
		int dv, du;

		p0 = &t->points[i - 1];
		p1 = &t->points[i];
		if (ocv_mv > p0->ocv_mv || ocv_mv < p1->ocv_mv)
			continue;
		dv = p0->ocv_mv - p1->ocv_mv;
		du = p1->used_mah - p0->used_mah;
		if (dv <= 0)
			return p0->used_mah;
		return p0->used_mah +
		       DIV_ROUND_CLOSEST((p0->ocv_mv - ocv_mv) * du, dv);
	}
	return mt6375_zcv_qmax(t);
}

/* pack resistance at a state of charge, mOhm */
static int mt6375_zcv_r_at_soc(const struct mt6375_zcv_table *t, int soc_pm)
{
	int qmax = mt6375_zcv_qmax(t);
	int used = qmax - DIV_ROUND_CLOSEST(soc_pm * qmax, 100000);
	const struct opd_zcv_point *p0, *p1;
	int i;

	used = clamp(used, 0, qmax);
	if (used <= t->points[0].used_mah)
		return t->points[0].r_mohm;
	for (i = 1; i < t->num; i++) {
		int du, dr;

		p0 = &t->points[i - 1];
		p1 = &t->points[i];
		if (used > p1->used_mah)
			continue;
		du = p1->used_mah - p0->used_mah;
		dr = p1->r_mohm - p0->r_mohm;
		if (du <= 0)
			return p0->r_mohm;
		return p0->r_mohm +
		       DIV_ROUND_CLOSEST((used - p0->used_mah) * dr, du);
	}
	return t->points[t->num - 1].r_mohm;
}

/* find the two temperature tables bracketing temp_c; w = 0..1000 to i1 */
static void mt6375_zcv_pick(int temp_c, int *i0, int *i1, int *w)
{
	int n = ARRAY_SIZE(mt6375_zcv_tables);
	int i;

	if (temp_c >= mt6375_zcv_tables[0].temp_c) {
		*i0 = *i1 = 0;
		*w = 0;
		return;
	}
	if (temp_c <= mt6375_zcv_tables[n - 1].temp_c) {
		*i0 = *i1 = n - 1;
		*w = 0;
		return;
	}
	for (i = 1; i < n; i++) {
		if (temp_c >= mt6375_zcv_tables[i].temp_c) {
			int t0 = mt6375_zcv_tables[i - 1].temp_c;
			int t1 = mt6375_zcv_tables[i].temp_c;

			*i0 = i - 1;
			*i1 = i;
			*w = DIV_ROUND_CLOSEST((t0 - temp_c) * 1000, t0 - t1);
			return;
		}
	}
	*i0 = *i1 = n - 1;
	*w = 0;
}

/* SOC in 0.001 % (0..100000) for an OCV; optionally returns pack R */
static int mt6375_zcv_soc_from_ocv(int ocv_mv, int temp_c, int *r_mohm)
{
	const struct mt6375_zcv_table *t0, *t1;
	int i0, i1, w, soc0, soc1;

	mt6375_zcv_pick(temp_c, &i0, &i1, &w);
	t0 = &mt6375_zcv_tables[i0];
	t1 = &mt6375_zcv_tables[i1];

	soc0 = 100000 - DIV_ROUND_CLOSEST(
			mt6375_zcv_used_at_ocv(t0, ocv_mv) * 100000,
			mt6375_zcv_qmax(t0));
	soc1 = 100000 - DIV_ROUND_CLOSEST(
			mt6375_zcv_used_at_ocv(t1, ocv_mv) * 100000,
			mt6375_zcv_qmax(t1));
	soc0 = clamp(soc0, 0, 100000);
	soc1 = clamp(soc1, 0, 100000);
	if (r_mohm) {
		int r0 = mt6375_zcv_r_at_soc(t0, soc0);
		int r1 = mt6375_zcv_r_at_soc(t1, soc1);

		*r_mohm = r0 + DIV_ROUND_CLOSEST((r1 - r0) * w, 1000);
	}
	return soc0 + DIV_ROUND_CLOSEST((soc1 - soc0) * w, 1000);
}

/* initialise the estimator from the OCV at probe / first valid sample */
static void mt6375_capacity_reset(struct mt6375_chg *chip)
{
	s64 qmax_uah = (s64)qmax_mah * 1000;
	int r_mohm = 50, ocv, soc;

	/* first OCV lookup only gives us the pack resistance to remove I*R */
	mt6375_zcv_soc_from_ocv(chip->vbat_mv, batt_temp_c, &r_mohm);
	r_mohm = clamp(r_mohm, 10, 500);
	ocv = chip->vbat_mv - DIV_ROUND_CLOSEST(
			(s64)chip->ibat_signed_ma * r_mohm, 1000);
	soc = mt6375_zcv_soc_from_ocv(clamp(ocv, 2500, 4500), batt_temp_c, NULL);

	chip->cap_uah = qmax_uah * soc / 100000;
	chip->cap_soc = soc;
	chip->cap_pct = clamp(DIV_ROUND_CLOSEST(soc, 1000), 0, 100);
	chip->cap_last_pct = chip->cap_pct;
	chip->cap_last = ktime_get();
	chip->cap_sync_ms = 0;
	chip->cap_valid = true;
}

/* returns true when the integer percent changed */
static bool mt6375_capacity_update(struct mt6375_chg *chip)
{
	s64 qmax_uah = (s64)qmax_mah * 1000;
	s64 dt_ms, dq_uah, cc_soc;
	int r_mohm = 50, ocv, soc_ocv, pct, tau_ms, k;
	bool charging, rest;

	if (!adc_en || chip->vbat_mv <= 0)
		return false;

	charging = mt6375_is_charging(chip);
	if (!chip->cap_valid) {
		chip->ibat_filt_ma = chip->ibat_signed_ma;
		mt6375_capacity_reset(chip);
		return true;
	}

	/* the charger's IBAT sample ripples between 0 and ~300 mA */
	chip->ibat_filt_ma += (chip->ibat_signed_ma - chip->ibat_filt_ma) / 4;

	dt_ms = ktime_ms_delta(ktime_get(), chip->cap_last);
	chip->cap_last = ktime_get();
	if (dt_ms <= 0)
		return false;
	if (dt_ms > 10000)	/* suspend or a stalled poll: do not invent charge */
		dt_ms = 10000;

	mt6375_zcv_soc_from_ocv(chip->vbat_mv, batt_temp_c, &r_mohm);
	r_mohm = clamp(r_mohm, 10, 500);
	ocv = chip->vbat_mv - DIV_ROUND_CLOSEST(
			(s64)chip->ibat_filt_ma * r_mohm, 1000);
	ocv = clamp(ocv, 2500, 4500);
	soc_ocv = mt6375_zcv_soc_from_ocv(ocv, batt_temp_c, NULL);

	/* anchors the OCV curve cannot provide by itself */
	if (charging && (chip->ic_stat == MT6375_IC_EOC ||
			 chip->ic_stat == MT6375_IC_DONE))
		soc_ocv = 100000;
	if (charging && ocv >= 4400 && abs(chip->ibat_filt_ma) < 300)
		soc_ocv = max(soc_ocv, 99000);
	if (!charging && !chip->vbus && ocv <= 3300)
		soc_ocv = 0;

	dq_uah = (s64)chip->ibat_filt_ma * dt_ms / 3600;
	chip->cap_uah = clamp(chip->cap_uah + dq_uah, 0, qmax_uah);
	cc_soc = chip->cap_uah * 100000 / qmax_uah;

	/*
	 * Pull towards the OCV estimate once per window.  The correction is
	 * applied in a 20 s window so integer maths never rounds it to zero
	 * at the 200 ms poll rate; a single poll is far too short against
	 * the 20 min time constant.  Charge overpotential makes the loaded
	 * charging voltage read high, so that case gets the longest tau.
	 */
	chip->cap_sync_ms += dt_ms;
	if (chip->cap_sync_ms >= 20000) {
		int win = chip->cap_sync_ms;

		chip->cap_sync_ms = 0;
		rest = abs(chip->ibat_filt_ma) < 100;
		if (charging)
			tau_ms = rest ? 300000 : max(soc_tau_s, 300) * 1000;
		else
			/* IBAT only measures charge current on this chip,
			 * so a discharging pack has no usable current and
			 * the loaded voltage is the only hint: be slow. */
			tau_ms = 600000;
		k = clamp(DIV_ROUND_CLOSEST(win * 1000, tau_ms), 0, 200);
		cc_soc += (soc_ocv - cc_soc) * k / 1000;
		cc_soc = clamp(cc_soc, 0, 100000);
		chip->cap_uah = qmax_uah * cc_soc / 100000;
	}
	chip->cap_soc = cc_soc;

	pct = clamp(DIV_ROUND_CLOSEST((int)chip->cap_soc, 1000), 0, 100);
	if (pct == chip->cap_pct)
		return false;
	chip->cap_last_pct = chip->cap_pct;
	chip->cap_pct = pct;
	dev_info(chip->dev,
		 "capacity %d%% -> %d%% (ocv=%d mV vbat=%d mV ibat=%d mA raw=0x%04x r=%d mOhm cc=%d%%)\n",
		 chip->cap_last_pct, chip->cap_pct, ocv, chip->vbat_mv,
		 chip->ibat_filt_ma, chip->ibat_raw, r_mohm,
		 (int)DIV_ROUND_CLOSEST(cc_soc, 1000));
	return true;
}

/*
 * IBAT is the only signed ADC channel.  Charge current reads positive.
 * Discharge current comes back either as two's complement or as
 * sign+magnitude depending on the chip bank, so accept both and let the
 * charge state resolve the sign of an unsigned magnitude.
 */
static int mt6375_adc_ibat_signed(struct mt6375_chg *chip, bool charging,
				  int *ma)
{
	int raw, ret, mag, tc;

	ret = mt6375_adc_read(chip, MT6375_ADC_CH_IBAT, &raw);
	if (ret)
		return ret;
	raw &= 0xffff;
	chip->ibat_raw = raw;
	mag = (raw & 0x7fff) * 2500 / 1000;
	tc = (int)(s16)raw * 2500 / 1000;

	if (raw & 0x8000) {
		if (tc >= -8000)
			*ma = tc;		/* two's complement */
		else
			*ma = charging ? mag : -mag;	/* sign+magnitude */
	} else {
		*ma = charging ? mag : -mag;
	}
	*ma = clamp(*ma, -8000, 8000);
	return 0;
}

static const enum power_supply_property mt6375_usb_props[] = {
	POWER_SUPPLY_PROP_ONLINE,
	POWER_SUPPLY_PROP_PRESENT,
	POWER_SUPPLY_PROP_STATUS,
	POWER_SUPPLY_PROP_USB_TYPE,
	POWER_SUPPLY_PROP_VOLTAGE_NOW,
	POWER_SUPPLY_PROP_CURRENT_NOW,
	POWER_SUPPLY_PROP_INPUT_CURRENT_LIMIT,
	POWER_SUPPLY_PROP_CONSTANT_CHARGE_CURRENT,
	POWER_SUPPLY_PROP_CONSTANT_CHARGE_VOLTAGE,
	POWER_SUPPLY_PROP_CHARGE_TERM_CURRENT,
};

static const enum power_supply_property mt6375_ac_props[] = {
	POWER_SUPPLY_PROP_ONLINE,
};

static const enum power_supply_property mt6375_batt_props[] = {
	POWER_SUPPLY_PROP_PRESENT,
	POWER_SUPPLY_PROP_TECHNOLOGY,
	POWER_SUPPLY_PROP_VOLTAGE_NOW,
	POWER_SUPPLY_PROP_CURRENT_NOW,
	POWER_SUPPLY_PROP_POWER_NOW,
	POWER_SUPPLY_PROP_STATUS,
	POWER_SUPPLY_PROP_CAPACITY,
	POWER_SUPPLY_PROP_TEMP,
	POWER_SUPPLY_PROP_CHARGE_NOW,
	POWER_SUPPLY_PROP_CHARGE_FULL,
	POWER_SUPPLY_PROP_CHARGE_FULL_DESIGN,
	POWER_SUPPLY_PROP_ENERGY_FULL_DESIGN,
	POWER_SUPPLY_PROP_ENERGY_FULL,
	POWER_SUPPLY_PROP_ENERGY_NOW,
	POWER_SUPPLY_PROP_HEALTH,
};

static int mt6375_usb_get_property(struct power_supply *psy,
				   enum power_supply_property psp,
				   union power_supply_propval *val)
{
	struct mt6375_chg *chip = power_supply_get_drvdata(psy);

	switch (psp) {
	case POWER_SUPPLY_PROP_ONLINE:
	case POWER_SUPPLY_PROP_PRESENT:
		val->intval = chip->vbus;
		break;
	case POWER_SUPPLY_PROP_STATUS:
		val->intval = mt6375_status(chip);
		break;
	case POWER_SUPPLY_PROP_USB_TYPE:
		val->intval = mt6375_usb_type(chip->port_stat);
		break;
	case POWER_SUPPLY_PROP_VOLTAGE_NOW:
		val->intval = chip->vbus_mv * 1000;
		break;
	case POWER_SUPPLY_PROP_CURRENT_NOW:
		val->intval = chip->ibus_ma * 1000;
		break;
	case POWER_SUPPLY_PROP_INPUT_CURRENT_LIMIT:
		val->intval = chip->vbus_ma * 1000;
		break;
	case POWER_SUPPLY_PROP_CONSTANT_CHARGE_CURRENT:
		val->intval = ichg_ma * 1000;
		break;
	case POWER_SUPPLY_PROP_CONSTANT_CHARGE_VOLTAGE:
		val->intval = cv_mv * 1000;
		break;
	case POWER_SUPPLY_PROP_CHARGE_TERM_CURRENT:
		val->intval = ieoc_ma * 1000;
		break;
	default:
		return -EINVAL;
	}
	return 0;
}

static int mt6375_ac_get_property(struct power_supply *psy,
				  enum power_supply_property psp,
				  union power_supply_propval *val)
{
	struct mt6375_chg *chip = power_supply_get_drvdata(psy);

	switch (psp) {
	case POWER_SUPPLY_PROP_ONLINE:
		val->intval = chip->vbus &&
			      mt6375_type_is_dcp(mt6375_usb_type(chip->port_stat));
		break;
	default:
		return -EINVAL;
	}
	return 0;
}

static int mt6375_batt_get_property(struct power_supply *psy,
				    enum power_supply_property psp,
				    union power_supply_propval *val)
{
	struct mt6375_chg *chip = power_supply_get_drvdata(psy);
	s64 qmax_uah = (s64)qmax_mah * 1000;

	switch (psp) {
	case POWER_SUPPLY_PROP_PRESENT:
		val->intval = 1;
		break;
	case POWER_SUPPLY_PROP_TECHNOLOGY:
		val->intval = POWER_SUPPLY_TECHNOLOGY_LION;
		break;
	case POWER_SUPPLY_PROP_VOLTAGE_NOW:
		val->intval = chip->vbat_mv * 1000;
		break;
	case POWER_SUPPLY_PROP_CURRENT_NOW:
		/* positive = charging, as upower expects */
		val->intval = chip->ibat_filt_ma * 1000;
		break;
	case POWER_SUPPLY_PROP_POWER_NOW:
		/* mA * mV = uW, so upower's energy-rate does not rely on
		 * differencing ENERGY_NOW across an OCV correction step */
		val->intval = chip->ibat_filt_ma * chip->vbat_mv;
		break;
	case POWER_SUPPLY_PROP_STATUS:
		val->intval = mt6375_status(chip);
		break;
	case POWER_SUPPLY_PROP_CAPACITY:
		if (!chip->cap_valid)
			return -ENODATA;
		val->intval = chip->cap_pct;
		break;
	case POWER_SUPPLY_PROP_TEMP:
		/* No pack NTC: TEMPJC is the only real sensor.  Report it as a
		 * conservative pack estimate (die >= cell) once sampled. */
		val->intval = mt6375_batt_temp_est_c(chip) * 10;
		break;
	case POWER_SUPPLY_PROP_CHARGE_NOW:
		if (!chip->cap_valid)
			return -ENODATA;
		val->intval = (int)clamp_t(s64, chip->cap_uah, 0, qmax_uah);
		break;
	case POWER_SUPPLY_PROP_CHARGE_FULL:
	case POWER_SUPPLY_PROP_CHARGE_FULL_DESIGN:
		val->intval = qmax_uah;
		break;
	case POWER_SUPPLY_PROP_ENERGY_FULL_DESIGN:
	case POWER_SUPPLY_PROP_ENERGY_FULL:
		val->intval = design_uwh;
		break;
	case POWER_SUPPLY_PROP_ENERGY_NOW:
		if (!chip->cap_valid)
			return -ENODATA;
		val->intval = (int)((s64)design_uwh * chip->cap_soc / 100000);
		break;
	case POWER_SUPPLY_PROP_HEALTH:
		val->intval = POWER_SUPPLY_HEALTH_GOOD;
		break;
	default:
		return -EINVAL;
	}
	return 0;
}

static const struct power_supply_desc mt6375_usb_desc = {
	.name = "mt6375-usb",
	.type = POWER_SUPPLY_TYPE_USB,
	.usb_types = BIT(POWER_SUPPLY_USB_TYPE_UNKNOWN) |
		     BIT(POWER_SUPPLY_USB_TYPE_SDP) |
		     BIT(POWER_SUPPLY_USB_TYPE_CDP) |
		     BIT(POWER_SUPPLY_USB_TYPE_DCP),
	.properties = mt6375_usb_props,
	.num_properties = ARRAY_SIZE(mt6375_usb_props),
	.get_property = mt6375_usb_get_property,
};

static const struct power_supply_desc mt6375_ac_desc = {
	.name = "mt6375-ac",
	.type = POWER_SUPPLY_TYPE_MAINS,
	.properties = mt6375_ac_props,
	.num_properties = ARRAY_SIZE(mt6375_ac_props),
	.get_property = mt6375_ac_get_property,
};

static const struct power_supply_desc mt6375_batt_desc = {
	.name = "mt6375-battery",
	.type = POWER_SUPPLY_TYPE_BATTERY,
	.properties = mt6375_batt_props,
	.num_properties = ARRAY_SIZE(mt6375_batt_props),
	.get_property = mt6375_batt_get_property,
};

/* ------------------------------------------------------------------ */
/* poll                                                               */
/* ------------------------------------------------------------------ */

/* one-shot summary of the initial estimate, after the first ADC sample */
static void mt6375_log_capacity(struct mt6375_chg *chip)
{
	if (chip->cap_logged || !chip->cap_valid)
		return;
	dev_info(chip->dev,
		 "capacity=%d%% (OCV+Coulomb, vbat=%d mV ibat=%d mA, qmax=%d mAh, %d C)\n",
		 chip->cap_pct, chip->vbat_mv, chip->ibat_filt_ma,
		 qmax_mah, batt_temp_c);
	chip->cap_logged = true;
}

/* returns 1 when something user visible changed */
static int mt6375_refresh(struct mt6375_chg *chip)
{
	struct device *dev = chip->dev;
	bool old_vbus = chip->vbus;
	bool cap_changed = false;
	u8 ic_stat = chip->ic_stat, port_stat = chip->port_stat;
	u8 pwr = 0, top1 = chip->chg_top1;
	int old_vbus_mv = chip->vbus_mv, old_ibus_ma = chip->ibus_ma;
	int ret;

	ret = mt6375_read8(chip, MT6375_REG_PWR_RDY, &pwr);
	if (ret)
		goto err;
	ret = mt6375_read8(chip, MT6375_REG_IC_STAT, &ic_stat);
	if (ret)
		goto err;
	ret = mt6375_read8(chip, MT6375_REG_PORT_STAT, &port_stat);
	if (ret)
		goto err;
	ret = mt6375_read8(chip, MT6375_REG_TOP1, &top1);
	if (ret)
		goto err;

	if (pwr & BIT(0)) {
		chip->vbus_gone = 0;
		chip->vbus = true;
	} else if (chip->vbus) {
		/*
		 * ST_PWR_RDY is not a pure VBUS comparator: the PMU drops it
		 * for a sample or two while the charge path is re-programmed
		 * (AICR/ICHG/BC1.2).  Treating one such sample as a detach
		 * produced a 1 Hz attach/detach loop that re-ran BC1.2 and
		 * repeatedly stole D+/D- from the SoC.  Attach stays
		 * immediate; detach needs three consecutive samples (600 ms).
		 */
		if (++chip->vbus_gone >= 3) {
			chip->vbus = false;
			chip->vbus_gone = 0;
		}
	}
	if (chip->vbus && chip->otg_on &&
	    time_after(jiffies, chip->otg_grace)) {
		/*
		 * Community invariant: the OTG boost and charger input are
		 * never on together.  vbus_always_on in the TCPC glue can
		 * leave the boost running across a role change; if the
		 * charger now sees real input VBUS, drop the boost so
		 * BUCK_EN/CHG_EN can take over and the port actually sinks
		 * current instead of fighting the source.
		 */
		dev_warn_ratelimited(dev,
				     "input VBUS while OTG on: forcing boost off\n");
		mt6375_otg_disable(chip);
		chip->applied_chg = false;
		chip->applied_type = 0xff;
	}
	if (!old_vbus && chip->vbus) {
		if (!dry_run) {
			/*
			 * A PD source (dock or PD charger) sends
			 * Source_Capabilities within a few hundred ms and is a
			 * data partner, not a legacy charger.  Running BC1.2
			 * on it moves D+/D- to the PMU and kills USB2 behind
			 * the dock.  Hold D+/D- on the SoC and give PD a
			 * moment before falling back to BC1.2.
			 */
			mt6375_usbsw_set(chip, true,
					 "VBUS attach: wait for PD");
			chip->bc12_pending = jiffies +
					     msecs_to_jiffies(MT6375_PD_WAIT_MS);
		}
		/*
		 * Catch the VBUS edge before the port type / PD contract is
		 * known.  Without this the first 200 ms run at whatever the
		 * chip had, which is enough to brown out a pass-through dock
		 * and start a VBUS/TCPC reset loop.
		 */
		if (!dry_run) {
			mt6375_program_aicr(chip,
					    min(aicr_boot,
						MT6375_AICR_ATTACH_GUARD));
			chip->applied_type = 0xff;
			chip->applied_chg = false;
			chip->pd_aicr_ma = 0;
			chip->bc12_settled = false;
		}
	} else if (!chip->vbus) {
		if (old_vbus && !dry_run) {
			mt6375_update_bits(chip, MT6375_REG_BC12_FUNC,
					   MT6375_BC12_EN, 0);
			mt6375_usbsw_set(chip, true,
					 "VBUS detach: SoC owns D+/D-");
		}
		chip->bc12_active = false;
		chip->bc12_result = 0;
		chip->bc12_pending = 0;
		chip->bc12_settled = false;
	}

	/*
	 * BC1.2: only the PMU's fl_bc12_dn edge (0x1D3 bit7) completes the
	 * detection.  Until it settles (or 3 s pass) D+/D- stay on the
	 * charger, so a slow partner is never frozen into the type that
	 * happened to be latched at a timer deadline.
	 */
	if (!dry_run && !fastchg_suspended && chip->bc12_pending &&
	    time_after_eq(jiffies, chip->bc12_pending)) {
		chip->bc12_pending = 0;
		if (chip->vbus && !chip->otg_on && mt6375_port_is_sink()) {
			if (mt6375_pd_contract(chip))
				dev_info(chip->dev,
					 "bc12: skipped, PD contract active; D+/D- stay on SoC\n");
			else if (mt6375_vbus_boosted(chip))
				/* The cached ADC can still show the previous grant. */
				chip->bc12_pending = jiffies + msecs_to_jiffies(MT6375_PD_WAIT_MS);
			else
				mt6375_bc12_start(chip,
						  "VBUS attach: BC1.2 owns D+/D-");
		}
	}

	/*
	 * A contract can also appear while the window is still open (slow
	 * dock controller).  Stop at once and hand D+/D- back: a PD source
	 * is a data partner, not a charger to detect.
	 */
	if (!dry_run && chip->bc12_active && chip->vbus && !chip->otg_on &&
	    (mt6375_pd_contract(chip) || mt6375_vbus_boosted(chip))) {
		mt6375_update_bits(chip, MT6375_REG_BC12_FUNC,
				   MT6375_BC12_EN, 0);
		chip->bc12_active = false;
		mt6375_usbsw_set(chip, true,
				 "fast-charge: abort BC1.2, SoC owns D+/D-");
		dev_info(chip->dev,
			 "bc12: aborted (PD contract or VBUS boosted %dmV); D+/D- back to SoC\n",
			 chip->vbus_mv);
	}

	if (!dry_run && chip->bc12_active) {
		if (chip->vbus && !chip->otg_on && mt6375_port_is_sink()) {
			u8 ps = 0;
			int bret = mt6375_bc12_poll(chip, &ps);

			if (bret > 0) {
				mt6375_bc12_settle(chip, ps);
				port_stat = ps;
			} else if (bret < 0) {
				dev_warn_ratelimited(dev,
						     "bc12: poll failed: %d\n",
						     bret);
			}
		} else {
			/* VBUS gone or the boost took the port over. */
			chip->bc12_active = false;
		}
	}
	chip->ic_stat = ic_stat & 0x0f;
	/*
	 * If the PMU drops PORT_STAT back to 0 after a result settled (seen
	 * on this board), keep the accepted type while VBUS stays up: a
	 * transient 0 must not drag AICR from aicr_dcp down to aicr_sdp.
	 */
	if (!(port_stat & 0x0f) && chip->vbus && chip->bc12_result)
		port_stat = chip->bc12_result;
	chip->port_stat = port_stat & 0x0f;
	chip->chg_top1 = top1;

	/*
	 * TOP1.bit2 is the hardware latch of the boost.  If it is gone while
	 * we still believe OTG is on, the chip (not tcpm) dropped VBUS.
	 */
	if (chip->otg_on && !(top1 & BIT(2)))
		dev_warn_ratelimited(dev,
			"otg: OTG_EN cleared behind our back (top1=0x%02x ic_stat=%u vbus=%d)\n",
			top1, chip->ic_stat, chip->vbus);

	/*
	 * During a PD contract mt6375_follow_pd() owns AICR; reporting the
	 * BC1.2 estimate here would show 1 A in INPUT_CURRENT_LIMIT (BC1.2
	 * was skipped, PORT_STAT is 0) while the hardware runs at the
	 * contract's current.
	 */
	if (chip->pd_aicr_ma)
		chip->vbus_ma = chip->pd_aicr_ma;
	else
		chip->vbus_ma = chip->vbus ?
			(mt6375_type_is_dcp(mt6375_usb_type(chip->port_stat)) ?
			 aicr_dcp : aicr_sdp) : 0;

	if (adc_en) {
		ret = mt6375_adc_mv(chip, MT6375_ADC_CH_VBUS, &chip->vbus_mv);
		if (ret) {
			dev_warn_ratelimited(dev, "VBUS ADC failed: %d\n", ret);
			chip->vbus_mv = 0;
		}
		ret = mt6375_adc_ma(chip, MT6375_ADC_CH_IBUS, &chip->ibus_ma);
		if (ret) {
			dev_warn_ratelimited(dev, "IBUS ADC failed: %d\n", ret);
			chip->ibus_ma = 0;
		}
		ret = mt6375_adc_ibat_signed(chip, mt6375_is_charging(chip),
					     &chip->ibat_signed_ma);
		if (ret) {
			dev_warn_ratelimited(dev, "IBAT ADC failed: %d\n", ret);
			chip->ibat_signed_ma = 0;
		}
		chip->ibat_ma = abs(chip->ibat_signed_ma);
		ret = mt6375_adc_mv(chip, MT6375_ADC_CH_VBAT, &chip->vbat_mv);
		if (ret) {
			dev_warn_ratelimited(dev, "VBAT ADC failed: %d\n", ret);
			chip->vbat_mv = 0;
		}
		/*
		 * TEMPJC feeds the mt6375-charger thermal zone (monitor only;
		 * the pack NTC is not populated).  Cached here under chip->lock
		 * so get_temp never races an in-flight ADC transaction.
		 */
		if (!mt6375_adc_tjc_c(chip, &chip->tjc_c))
			chip->tjc_valid = true;
		if (mt6375_capacity_update(chip))
			cap_changed = true;
		mt6375_log_capacity(chip);
	}

	if (!dry_run && chip->vbus && !chip->otg_on) {
		enum power_supply_usb_type type = mt6375_usb_type(chip->port_stat);

		if (!chip->applied_chg) {
			/*
			 * Enable charging while still on the attach guard;
			 * the BC1.2 result or the PD contract below decides
			 * the real input limit.
			 */
			mt6375_program_charger(chip);
			chip->applied_type = type;
		} else if (!fastchg_suspended && !chip->pd_aicr_ma && chip->bc12_settled &&
			   type != chip->applied_type) {
			int ma = mt6375_type_is_dcp(type) ? aicr_dcp : aicr_sdp;

			mt6375_program_aicr(chip, ma);
			chip->applied_type = type;
		}
	}

	/*
	 * A PD contract overrides BC1.2: the port may still report SDP while
	 * a 9 V/2 A contract is active, and the BC1.2 block above would keep
	 * re-imposing the 1 A limit.
	 */
	if (!dry_run && !fastchg_suspended && chip->vbus && !chip->otg_on)
		mt6375_follow_pd(chip);

	/*
	 * Route D+/D- while the window is open.  The settle step decides the
	 * final owner; until then BC1.2 needs the charger on the lines, and
	 * mtu3 may re-init the PHY (clearing BC11) after we claimed it, so
	 * re-assert on every poll.  mt6375_usbsw_set() is a no-op when the
	 * hardware already agrees.
	 */
	if (!dry_run) {
		if (!chip->vbus) {
			chip->bc12_active = false;
		} else if (chip->otg_on) {
			mt6375_usbsw_set(chip, true, "OTG/host");
			chip->bc12_active = false;
		} else if (chip->bc12_active) {
			mt6375_usbsw_set(chip, false,
					 "BC1.2 detection window");
		}
	}

	if (chip->otg_on)
		mt6375_otg_fault_log(chip);

	if (verbose)
		dev_info(dev,
			 "poll: pwr_rdy=%u ic_stat=%u port_stat=%u top1=0x%02x vbus=%dmV ibus=%dmA ibat=%dmA raw=0x%04x vbat=%dmV\n",
			 chip->vbus, chip->ic_stat, chip->port_stat,
			 chip->chg_top1, chip->vbus_mv, chip->ibus_ma,
			 chip->ibat_ma, chip->ibat_raw, chip->vbat_mv);

	if (chip->vbus != old_vbus || chip->ic_stat != ic_stat ||
	    chip->port_stat != port_stat || cap_changed ||
	    abs(chip->vbus_mv - old_vbus_mv) >= 50 ||
	    abs(chip->ibus_ma - old_ibus_ma) >= 50)
		return 1;
	return 0;
err:
	dev_warn_ratelimited(dev, "register read failed: %d\n", ret);
	return 0;
}

static void mt6375_poll_work(struct work_struct *work)
{
	struct mt6375_chg *chip = container_of(to_delayed_work(work),
					       struct mt6375_chg, poll_work);
	bool detecting;
	int changed;
	int old_tjc_c = chip->tjc_c;
	bool old_tjc_valid = chip->tjc_valid;

	mutex_lock(&chip->lock);
	changed = mt6375_refresh(chip);
	detecting = chip->bc12_active;
	mutex_unlock(&chip->lock);

	if (changed) {
		power_supply_changed(chip->usb_psy);
		power_supply_changed(chip->ac_psy);
		if (chip->batt_psy)
			power_supply_changed(chip->batt_psy);
	}

	/*
	 * Refresh the mt6375-charger zone when TEMPJC moved so the cached
	 * temperature and netlink listeners stay current.  get_temp is also
	 * called directly on sysfs reads, so this is for last_temperature and
	 * change notification, not for sysfs freshness.
	 */
	if (chip->chg_tzd && chip->tjc_valid &&
	    (!old_tjc_valid || chip->tjc_c != old_tjc_c))
		thermal_zone_device_update(chip->chg_tzd,
					   THERMAL_EVENT_UNSPECIFIED);

	/*
	 * fl_bc12_dn is polled, not requested as an IRQ, so the 3 s window
	 * needs a step finer than the user's poll_ms (usually 200 ms) to see
	 * the edge and to retest SDP/CDP promptly.
	 */
	schedule_delayed_work(&chip->poll_work,
			      msecs_to_jiffies(detecting ? 100 :
					       max(poll_ms, 100)));
}

/*
 * MT6375 die temperature (TEMPJC) thermal zone.  The pack NTC is not
 * populated, so this is the only real temperature sensor on the board: it
 * feeds both the charger thermal zone and the battery-temperature estimate.
 * The passive trip binds the mt6375-charger cooling device, which suspends
 * the main charger while the die is hot; the critical trip lets the thermal
 * core run its emergency shutdown path.
 */
#define MT6375_CHG_TRIP_PASSIVE_MC	80000
#define MT6375_CHG_TRIP_CRITICAL_MC	110000

static const struct thermal_trip mt6375_charger_trips[] = {
	{
		.temperature = MT6375_CHG_TRIP_PASSIVE_MC,
		.hysteresis = 5000,
		.type = THERMAL_TRIP_PASSIVE,
	},
	{
		.temperature = MT6375_CHG_TRIP_CRITICAL_MC,
		.hysteresis = 5000,
		.type = THERMAL_TRIP_CRITICAL,
	},
};

static int mt6375_set_suspend_state(enum mt6375_suspend_owner owner, bool on);

static int mt6375_charger_get_temp(struct thermal_zone_device *tz, int *temp)
{
	struct mt6375_chg *chip = thermal_zone_device_priv(tz);

	if (!chip->tjc_valid)
		return -ENODATA;
	*temp = chip->tjc_c * 1000;
	return 0;
}

static bool mt6375_charger_should_bind(struct thermal_zone_device *tz,
				       const struct thermal_trip *trip,
				       struct thermal_cooling_device *cdev,
				       struct cooling_spec *c)
{
	return trip->type == THERMAL_TRIP_PASSIVE &&
	       !strcmp(cdev->type, "mt6375-charger");
}

static const struct thermal_zone_device_ops mt6375_charger_tzd_ops = {
	.should_bind = mt6375_charger_should_bind,
	.get_temp = mt6375_charger_get_temp,
};

static int mt6375_chg_cdev_get_max_state(struct thermal_cooling_device *cdev,
					 unsigned long *state)
{
	*state = 1;
	return 0;
}

static int mt6375_chg_cdev_get_cur_state(struct thermal_cooling_device *cdev,
					 unsigned long *state)
{
	*state = thermal_suspended ? 1 : 0;
	return 0;
}

static int mt6375_chg_cdev_set_cur_state(struct thermal_cooling_device *cdev,
					 unsigned long state)
{
	if (state > 1)
		return -EINVAL;
	return mt6375_set_suspend_state(MT6375_SUSPEND_THERMAL, state != 0);
}

static const struct thermal_cooling_device_ops mt6375_chg_cdev_ops = {
	.get_max_state = mt6375_chg_cdev_get_max_state,
	.get_cur_state = mt6375_chg_cdev_get_cur_state,
	.set_cur_state = mt6375_chg_cdev_set_cur_state,
};

static void mt6375_unregister_tzd(void *data)
{
	struct mt6375_chg *chip = data;

	if (chip->chg_tzd) {
		thermal_zone_device_unregister(chip->chg_tzd);
		chip->chg_tzd = NULL;
	}
}

/* ------------------------------------------------------------------ */
/* probe / remove                                                      */
/* ------------------------------------------------------------------ */

/* Pause an unfinished BC1.2 window before handing off the battery.
 * Keep a pending detection for the next poll after the pump is released.
 */
static int mt6375_pause_bc12(struct mt6375_chg *chip)
{
	u8 func;
	int ret;

	ret = mt6375_read8(chip, MT6375_REG_BC12_FUNC, &func);
	if (ret)
		return ret;
	if (func & MT6375_BC12_EN) {
		ret = mt6375_write8(chip, MT6375_REG_BC12_FUNC, func & ~MT6375_BC12_EN);
		if (ret)
			return ret;
	}
	if (chip->bc12_active || (func & MT6375_BC12_EN)) {
		chip->bc12_active = false;
		chip->bc12_pending = jiffies + msecs_to_jiffies(MT6375_PD_WAIT_MS);
	}
	/* A previous attempt may have disabled detection but failed to
	 * release the PHY. Check the switch again on every acquisition.
	 */
	return mt6375_usbsw_set(chip, true, "fast-charge handoff");
}

static int mt6375_set_suspend_state(enum mt6375_suspend_owner owner, bool on)
{
	struct mt6375_chg *chip;
	bool new_manual, new_fastchg, new_thermal, new_effective;
	u8 top, target;
	int ret = 0;

	mutex_lock(&mt6375_primary_lock);
	chip = mt6375_primary;
	if (!chip) {
		ret = -ENODEV;
		goto out_unlock_primary;
	}
	if (dry_run) {
		ret = -EINVAL;
		goto out_unlock_primary;
	}

	new_manual = owner == MT6375_SUSPEND_MANUAL ? on : suspend_chg;
	new_fastchg = owner == MT6375_SUSPEND_FASTCHG ? on : fastchg_suspended;
	new_thermal = owner == MT6375_SUSPEND_THERMAL ? on : thermal_suspended;
	new_effective = new_manual || new_fastchg || new_thermal;

	mutex_lock(&chip->lock);
	if (chip->otg_on || (owner == MT6375_SUSPEND_FASTCHG && on &&
			     (!chip->vbus || !mt6375_port_is_sink() ||
			      chip->pd_aicr_ma || mt6375_pd_contract(chip)))) {
		ret = -EBUSY;
		goto out_unlock_chip;
	}
	ret = mt6375_read8(chip, MT6375_REG_TOP1, &top);
	if (ret)
		goto out_unlock_chip;
	if (top & BIT(2)) {
		ret = -EBUSY;
		goto out_unlock_chip;
	}
	if (new_fastchg && !fastchg_suspended) {
		ret = mt6375_pause_bc12(chip);
		if (ret)
			goto out_unlock_chip;
	}

	/* Save CHG_EN once, even if the other owner joins or leaves later.
	 * Preserve BUCK_EN and never turn on a previously disabled charger.
	 */
	if (!chip->chg_suspended && new_effective)
		restore_chg = !!(top & BIT(0));
	target = top;
	if (new_effective)
		target &= ~BIT(0);
	else if (chip->chg_suspended && restore_chg)
		target |= BIT(0);
	if (target != top) {
		ret = mt6375_write8(chip, MT6375_REG_TOP1, target);
		if (ret)
			goto out_unlock_chip;
	}
	suspend_chg = new_manual;
	fastchg_suspended = new_fastchg;
	thermal_suspended = new_thermal;
	chip->chg_suspended = new_effective;
	dev_info(chip->dev, "charger: CHG_EN=%d (manual=%d fastchg=%d thermal=%d)\n",
		 !!(target & BIT(0)), new_manual, new_fastchg, new_thermal);
out_unlock_chip:
	mutex_unlock(&chip->lock);
out_unlock_primary:
	mutex_unlock(&mt6375_primary_lock);
	return ret;
}

int opd_mt6375_set_fastchg_suspended(bool suspend)
{
	return mt6375_set_suspend_state(MT6375_SUSPEND_FASTCHG, suspend);
}
EXPORT_SYMBOL_GPL(opd_mt6375_set_fastchg_suspended);

static int mt6375_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct power_supply_config cfg = {};
	struct mt6375_chg *chip;
	u8 dev_info, pwr, ic, port;
	int vbus_mv = 0, ibus_ma = 0;
	int ret, i;

	chip = devm_kzalloc(dev, sizeof(*chip), GFP_KERNEL);
	if (!chip)
		return -ENOMEM;

	qmax_mah = clamp(qmax_mah, 1000, 20000);
	soc_tau_s = clamp(soc_tau_s, 300, 7200);
	batt_temp_c = clamp(batt_temp_c, -20, 60);

	chip->dev = dev;
	mutex_lock(&mt6375_primary_lock);
	chip->chg_suspended = suspend_chg || fastchg_suspended || thermal_suspended;
	mutex_unlock(&mt6375_primary_lock);
	mutex_init(&chip->lock);
	mutex_init(&chip->dump_lock);
	mutex_init(&chip->usbsw_lock);
	INIT_DELAYED_WORK(&chip->poll_work, mt6375_poll_work);
	platform_set_drvdata(pdev, chip);
	chip->reg = dev_get_regmap(dev->parent, NULL);
	if (!chip->reg)
		return dev_err_probe(dev, -ENODEV,
				     "parent MT6375 regmap unavailable\n");
	dev_info(dev, "transport=shared MFD regmap\n");
	chip->usb2_phy = devm_phy_get(dev, "usb2-phy");
	if (IS_ERR(chip->usb2_phy)) {
		ret = PTR_ERR(chip->usb2_phy);
		if (ret == -EPROBE_DEFER)
			return -EPROBE_DEFER;
		dev_warn(dev,
			 "no usb2-phy (%d): BC1.2 D+/D- routing disabled\n",
			 ret);
		chip->usb2_phy = NULL;
	}

	/* identification first: on mismatch nothing is written */
	ret = mt6375_read8(chip, MT6375_REG_DEV_INFO, &dev_info);
	if (ret)
		return dev_err_probe(dev, ret, "DEV_INFO read failed\n");
	if ((dev_info >> 4) != MT6375_VID)
		return dev_err_probe(dev, -ENODEV,
				     "unexpected DEV_INFO 0x%02x (VID 0x%x, want 0x%x)\n",
				     dev_info, dev_info >> 4, MT6375_VID);
	chip->dev_info = dev_info;

	/*
	 * The vendor applies vbus-ov/otg-lbp from DT at probe.  Without the
	 * 14.5 V input OVP a 9 V PD contract can sit above the reset default
	 * and trip protection.  Not fatal: 5 V charging still works.
	 */
	ret = mt6375_apply_vbus_limits(chip);
	if (ret)
		dev_warn(dev,
			 "VBUS limits not applied (%d): 9 V PD may trip OVP\n",
			 ret);

	/*
	 * The i2c-pio adapter may still be settling when the module loads;
	 * a single NACK here used to abort the whole probe and leave both
	 * the charger and tcpm unbound until a manual reload.
	 */
	for (i = 0; i < 5; i++) {
		ret = mt6375_read8(chip, MT6375_REG_PWR_RDY, &pwr);
		if (!ret)
			break;
		msleep(20);
	}
	if (ret)
		return dev_err_probe(dev, ret, "ST_PWR_RDY read failed\n");
	ret = mt6375_read8(chip, MT6375_REG_IC_STAT, &ic);
	if (ret)
		return dev_err_probe(dev, ret, "IC_STAT read failed\n");
	ret = mt6375_read8(chip, MT6375_REG_PORT_STAT, &port);
	if (ret)
		return dev_err_probe(dev, ret, "PORT_STAT read failed\n");

	chip->vbus = !!(pwr & BIT(0));
	chip->ic_stat = ic & 0x0f;
	chip->port_stat = port & 0x0f;
	/* set the initial cached AICR so INPUT_CURRENT_LIMIT is sane */
	chip->vbus_ma = chip->vbus ?
		(mt6375_type_is_dcp(mt6375_usb_type(chip->port_stat)) ?
		 aicr_dcp : aicr_sdp) : 0;

	if (adc_en) {
		if (!mt6375_adc_mv(chip, MT6375_ADC_CH_VBUS, &vbus_mv))
			chip->vbus_mv = vbus_mv;
		if (!mt6375_adc_ma(chip, MT6375_ADC_CH_IBUS, &ibus_ma))
			chip->ibus_ma = ibus_ma;
		if (!mt6375_adc_ibat_signed(chip, chip->vbus,
					    &chip->ibat_signed_ma))
			chip->ibat_ma = abs(chip->ibat_signed_ma);
		mt6375_adc_mv(chip, MT6375_ADC_CH_VBAT, &chip->vbat_mv);
		if (chip->vbat_mv > 0) {
			chip->ibat_filt_ma = chip->ibat_signed_ma;
			mt6375_capacity_reset(chip);
		}
		if (!mt6375_adc_tjc_c(chip, &chip->tjc_c))
			chip->tjc_valid = true;
	} else {
		dev_info(dev, "adc_en=0: VBUS/IBUS/IBAT not sampled\n");
	}

	mt6375_log_capacity(chip);

	dev_info(dev,
		 "DEV_INFO=0x%02x (VID=0x%x rev=%u) ST_PWR_RDY=%u IC_STAT=%u PORT_STAT=%u VBUS=%dmV IBUS=%dmA IBAT=%dmA\n",
		 chip->dev_info, chip->dev_info >> 4, chip->dev_info & 0x0f,
		 chip->vbus, chip->ic_stat, chip->port_stat,
		 chip->vbus_mv, chip->ibus_ma, chip->ibat_ma);

	/* TCPC: read-only report; never fatal for probe */
	mt6375_tcpc_probe(chip);

	dev_info(dev, "mode: dry_run=%d poll_ms=%d aicr_sdp=%d aicr_dcp=%d ichg=%d cv=%d ieoc=%d mivr=%d adc_en=%d\n",
		 dry_run, poll_ms, aicr_sdp, aicr_dcp, ichg_ma, cv_mv,
		 ieoc_ma, mivr_mv, adc_en);

	cfg.drv_data = chip;

	chip->usb_psy = devm_power_supply_register(dev, &mt6375_usb_desc, &cfg);
	if (IS_ERR(chip->usb_psy))
		return dev_err_probe(dev, PTR_ERR(chip->usb_psy),
				     "usb power_supply register failed\n");

	chip->ac_psy = devm_power_supply_register(dev, &mt6375_ac_desc, &cfg);
	if (IS_ERR(chip->ac_psy))
		return dev_err_probe(dev, PTR_ERR(chip->ac_psy),
				     "ac power_supply register failed\n");

	chip->batt_psy = devm_power_supply_register(dev, &mt6375_batt_desc, &cfg);
	if (IS_ERR(chip->batt_psy)) {
		dev_warn(dev, "battery power_supply not registered: %ld\n",
			 PTR_ERR(chip->batt_psy));
		chip->batt_psy = NULL;
	}

	/*
	 * Publish the MT6375 die (TEMPJC) temperature as a thermal zone with
	 * trips; the passive trip drives the mt6375-charger cooling device
	 * which suspends the main charger.  Not fatal if it fails (the rest
	 * of the charger driver keeps working without it).
	 */
	chip->chg_tzd = thermal_zone_device_register_with_trips(
				"mt6375-charger", mt6375_charger_trips,
				ARRAY_SIZE(mt6375_charger_trips), chip,
				&mt6375_charger_tzd_ops, NULL, 0, 0);
	if (IS_ERR(chip->chg_tzd)) {
		dev_warn(dev, "charger thermal zone not registered: %ld\n",
			 PTR_ERR(chip->chg_tzd));
		chip->chg_tzd = NULL;
	} else {
		ret = thermal_zone_device_enable(chip->chg_tzd);
		if (ret) {
			dev_warn(dev, "charger thermal zone not enabled: %d\n", ret);
			thermal_zone_device_unregister(chip->chg_tzd);
			chip->chg_tzd = NULL;
		} else {
			struct thermal_cooling_device *cdev;

			ret = devm_add_action_or_reset(dev, mt6375_unregister_tzd, chip);
			if (ret)
				return dev_err_probe(dev, ret,
						     "thermal zone cleanup setup failed\n");
			cdev = devm_thermal_cooling_device_register(dev,
					"mt6375-charger", chip,
					&mt6375_chg_cdev_ops);
			if (IS_ERR(cdev))
				dev_warn(dev, "charger cooling device not registered: %ld\n",
					 PTR_ERR(cdev));
		}
	}

	ret = devm_device_add_group(dev, &mt6375_attr_group);
	if (ret)
		return dev_err_probe(dev, ret, "otg_switch sysfs failed\n");

	/* VBUS source supply for the TCPC glue; absent node is not fatal */
	mt6375_register_vbus_regulator(chip);

	if (!dry_run) {
		ret = mt6375_otg_program_params(chip);
		if (ret)
			dev_warn(dev, "otg: prepare (OVP/LBP) failed: %d\n", ret);
	}

	if (!dry_run) {
		ret = mt6375_program_charger(chip);
		if (ret) {
			dev_err(dev, "charger programming failed: %d\n", ret);
			return ret;
		}
		/*
		 * Always arm a conservative input limit: the chip's reset
		 * default is far above what a 5 V/1.5 A pass-through dock can
		 * supply.  The poll raises it once the port type (or the PD
		 * contract) is known.
		 */
		mt6375_program_aicr(chip, aicr_boot);
		/*
		 * BC1.2 needs D+/D- on the charger before it is enabled, or
		 * PORT_STAT latches SDP and the input limit stays at 500 mA.
		 * With VBUS already up, open a real detection window instead
		 * of a bare BC12_EN=1 (which cannot restart a stale run).
		 */
		if (!fastchg_suspended && chip->vbus && mt6375_port_is_sink() &&
		    !mt6375_pd_contract(chip) && !mt6375_vbus_boosted(chip))
			mt6375_bc12_start(chip, "probe: BC1.2 owns D+/D-");
		else
			mt6375_update_bits(chip, MT6375_REG_BC12_FUNC,
					   MT6375_BC12_EN, 0);
	} else {
		dev_info(dev, "dry_run=1: no charger/OTG register written\n");
	}

	/*
	 * Report the real owner of D+/D-.  xsphy clears BC11 during
	 * u2_phy_instance_init(), so the hardware, not a cache, decides here.
	 */
	{
		u32 usbsw = 0;

		if (!mt6375_usbsw_read(chip, &usbsw)) {
			chip->usbsw_cleared =
				!(usbsw & MTK_USBPHYACR6_BC11);
			dev_info(dev,
				 "usbsw: USBPHYACR6=0x%08x owner=%s (probe)\n",
				 usbsw,
				 chip->usbsw_cleared ? "SoC" : "MT6375");
		}
	}
	if (usbsw_auto_clear)
		mt6375_usbsw_auto(chip);

	schedule_delayed_work(&chip->poll_work,
			      msecs_to_jiffies(chip->bc12_active ? 100 :
					       max(poll_ms, 100)));
	mutex_lock(&mt6375_primary_lock);
	mt6375_primary = chip;
	mutex_unlock(&mt6375_primary_lock);
	return 0;
}

static void mt6375_remove(struct platform_device *pdev)
{
	struct mt6375_chg *chip = platform_get_drvdata(pdev);

	mutex_lock(&mt6375_primary_lock);
	if (mt6375_primary == chip)
		mt6375_primary = NULL;
	mutex_unlock(&mt6375_primary_lock);
	cancel_delayed_work_sync(&chip->poll_work);

	mt6375_unregister_tzd(chip);

	mutex_lock(&chip->lock);
	if (chip->otg_on)
		mt6375_otg_disable(chip);
	/* Keep CHG_EN suspended across unbind if the external pump may
	 * still be running. Only disarm the main charger's watchdog.
	 */
	if (!dry_run)
		mt6375_update_bits(chip, MT6375_REG_WDT, BIT(3), 0);
	mutex_unlock(&chip->lock);
}

/* The parameter represents the manual vote only. The pump has its own
 * vote, released after SC8547A has successfully disabled conversion.
 */
static int mt6375_suspend_set(const char *val, const struct kernel_param *kp)
{
	int on, ret;

	(void)kp;
	ret = kstrtoint(val, 0, &on);
	if (ret)
		return ret;

	return mt6375_set_suspend_state(MT6375_SUSPEND_MANUAL, !!on);
}

static const struct kernel_param_ops mt6375_suspend_ops = {
	.set = mt6375_suspend_set,
	.get = param_get_bool,
};
module_param_cb(suspend_chg, &mt6375_suspend_ops, &suspend_chg, 0644);
MODULE_PARM_DESC(suspend_chg,
		 "Manual CHG_EN suspend vote, independent of the automatic pump vote");

static const struct of_device_id mt6375_of_match[] = {
	{ .compatible = "mediatek,mt6375-charger" },
	{ .compatible = "mediatek,mt6375-chg" },
	{ }
};
MODULE_DEVICE_TABLE(of, mt6375_of_match);

static struct platform_driver mt6375_driver = {
	.driver = {
		.name = "opd-mt6375",
		.of_match_table = mt6375_of_match,
	},
	.probe = mt6375_probe,
	.remove = mt6375_remove,
};
module_platform_driver(mt6375_driver);

MODULE_AUTHOR("OpenCode bring-up");
MODULE_DESCRIPTION("OPD2407 MT6375 charger / OTG MFD child");
MODULE_LICENSE("GPL");
