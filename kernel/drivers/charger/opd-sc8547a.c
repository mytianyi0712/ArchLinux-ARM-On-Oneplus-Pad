// SPDX-License-Identifier: GPL-2.0
/*
 * opd-sc8547a - SC8547A charge-pump / VOOC-PHY register driver for OPD2407
 *
 * The SC8547A handles the VOOC wire protocol and 2:1 conversion. This
 * driver routes D+/D- via GPIO115/134, services adapter frames via I2C,
 * and coordinates automatic pump control with the MT6375 main charger.
 *
 * DT:  sc8547a@6f { compatible = "oplus,sc8547a"; reg = <0x6f>; };
 *      ocp_reg / ovp_reg are read from DT if present (defaults 0x0b / 0x36,
 *      the stock dunhuang values).
 *
 * Verified on hardware (r246): device ID reg 0x36 = 0x67; SVOOC mode register
 * group writes and reads back consistently (REG_09 0x00->0x13, REG_11
 * 0x00->0x80 stick).  NOTE: the chip NACKs i2cdetect quick/write-only probes;
 * it only ACKs register-addressed byte-data access (use `i2cdetect -r`).
 */

#define pr_fmt(fmt) "opd-sc8547a: " fmt

#include <linux/debugfs.h>
#include <linux/delay.h>
#include <linux/interrupt.h>
#include <linux/irqdomain.h>
#include <linux/device.h>
#include <linux/errno.h>
#include <linux/gpio.h>
#include <linux/i2c.h>
#include <linux/init.h>
#include <linux/kernel.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/of.h>
#include <linux/power_supply.h>
#include <linux/random.h>
#include <linux/slab.h>
#include <linux/string.h>
#include <linux/fs.h>
#include <linux/seq_file.h>
#include <linux/uaccess.h>
#include <linux/workqueue.h>
#include <linux/jiffies.h>

#include "opd-mt6375.h"

/* ------------------------------------------------------------------ */
/* SC8547A register map (charge pump side, 0x00-0x3C)                 */
/* ------------------------------------------------------------------ */

#define SC8547_REG_00		0x00	/* VBAT_OVP[4:0] | cfg[7:5] */
#define SC8547_REG_01		0x01
#define SC8547_REG_02		0x02	/* VAC_OVP */
#define SC8547_REG_04		0x04	/* VBUS_OVP: b7 dis, [6:0] 6000+50*c mV */
#define SC8547_REG_05		0x05	/* IBUS_OCP/UCP: b7 ucp_dis b6 ocp_dis
					 * b5 fall_deg [3:0] ocp 1200+300*c */
#define SC8547_REG_06		0x06	/* status */
#define SC8547_REG_07		0x07	/* b7 CHG_EN, b6 RESET */
#define SC8547_REG_08		0x08	/* SS_TIMEOUT[7:5], b4 timeout_dis */
#define SC8547_REG_09		0x09	/* b5 ucp_rise_flag b4 ucp_rise_mask
					 * [2:0] watchdog */
#define SC8547_REG_0C		0x0C	/* CTRL4: b1 force VAC_OK, b7 IBUS_REG_EN */
#define SC8547_CTRL4_FORCE_VAC_OK	BIT(1)
/* SC8547A start row: the cp path writes this before closing the switch
 * (oplus_chg_v2.ko 0x1983e8-0x198424), and it is the same bit the vendor
 * header calls FORCE_VAC_OK.
 */
#define SC8547_CTRL4_SVOOC_START	BIT(1)
#define SC8547_REG_0D		0x0D
#define SC8547_REG_0E		0x0E	/* OVP/OCP status */
#define SC8547_REG_0F		0x0F	/* interrupt flag */
#define SC8547_REG_10		0x10	/* irq mask */
#define SC8547_REG_11		0x11	/* ADC_CTRL: b7 ADC_EN, b1 adc_done */
#define SC8547_REG_13		0x13	/* ichg, 2-byte big-endian */
#define SC8547_REG_15		0x15	/* vbus, 2-byte big-endian */
#define SC8547_REG_17		0x17	/* vac, 2-byte big-endian */
#define SC8547_REG_19		0x19	/* vsys(2) + vbat(2), big-endian */
#define SC8547_REG_1B		0x1B	/* vbat, 2-byte big-endian */
#define SC8547_REG_21		0x21	/* DPDM_CTRL: 0xc0=D+ HiZ, 0x21=DPDM on */
#define SC8547_REG_22		0x22
#define SC8547_REG_2B		0x2B	/* VOOC_CTRL: bit0 send-handshake */
#define SC8547_REG_2C		0x2C	/* TX pre-data low */
#define SC8547_REG_2D		0x2D
#define SC8547_REG_2E		0x2E	/* RX adapter info (word) */
#define SC8547_REG_30		0x30	/* vooc irq config */
#define SC8547_REG_31		0x31	/* pre-data (word) */
#define SC8547_REG_33		0x33	/* Loose_det */
#define SC8547_REG_34		0x34	/* hold time */
#define SC8547_REG_36		0x36	/* DEVICE_ID = 0x67 */
#define SC8547_REG_3A		0x3A
#define SC8547_REG_3C		0x3C

/* protocol-engine registers (0x40+, UFCS/VOOC messaging) - Phase 3 */
#define SC8547A_ADDR_DPDM_CTRL	0x21
#define SC8547A_ADDR_OTG_EN	0x3B
#define SC8547A_ADDR_UFCS_CTRL0	0x40
#define SC8547A_CMD_EN_CHIP	0x80
#define SC8547A_CMD_DIS_CHIP	0x00
#define SC8547A_CMD_EN_HANDSHAKE BIT(5)
#define SC8547A_ADDR_INT_FLAG1	0x41
#define SC8547A_ADDR_INT_FLAG2	0x42
#define SC8547A_FLAG_HANDSHAKE_SUCCESS BIT(6)
#define SC8547A_FLAG_HANDSHAKE_FAIL BIT(7)
#define SC8547A_ADDR_INT_FLAG3	0x43
#define SC8547A_ADDR_TX_LENGTH	0x47
#define SC8547A_ADDR_TX_BUFFER0	0x48
#define SC8547A_ADDR_RX_LENGTH	0x6C
#define SC8547A_ADDR_RX_BUFFER0	0x6D
#define SC8547A_ADDR_TXRX_CTRL	0xEA
#define SC8547A_CMD_CLR_TX_RX	0xC0
#define SC8547A_CMD_DPDM_EN	0x01
#define SC8547A_ADDR_UFCS_INT_MASK0	0x44
#define SC8547A_ADDR_UFCS_INT_MASK1	0x45
#define SC8547A_CMD_MASK_ACK_DISCARD	0x80
#define SC8547A_CMD_MASK_ACK_TIMEOUT	0x01
#define SC8547A_CMD_MASK_TRAINING_BYTE_ERROR	0x01
#define SC8547A_UFCS_OPTION2_CTRL	0xEB
#define SC8547A_ACK_RX_TIMEOUT_MASK	0xC0
#define SC8547A_10MS_AND_RX_FRAME_TIME	0x80
#define SC8547A_FLAG_NUM	3
#define SC8547A_FLAG_DATA_READY	BIT(2)

#define SC8547A_I2C_ADDR	0x6F
#define SC8547A_DEVICE_ID	0x67

/* REG_04 VBUS_OVP */
#define SC8547_VBUS_OVP_DIS_MASK	BIT(7)
#define SC8547_VBUS_OVP_DIS_SHIFT	7
/* REG_05 IBUS_OCP/UCP */
#define SC8547_IBUS_UCP_DIS_MASK	BIT(7)
#define SC8547_IBUS_UCP_DIS_SHIFT	7
#define SC8547_IBUS_OCP_DIS_MASK	BIT(6)
#define SC8547_IBUS_OCP_DIS_SHIFT	6
#define SC8547_IBUS_UCP_FALL_DEGLITCH_MASK BIT(5)
#define SC8547_IBUS_OCP_MASK	GENMASK(3, 0)
/* REG_06 */
#define SC8547_CP_SWITCHING_STAT	BIT(2)
/* REG_07 */
#define SC8547_CHG_EN		BIT(7)
/*
 * REG_07 write values.  Two device generations differ here: the plain
 * SC8547/SC8547D writes 0x84/0x04, the SC8547A (this one, REG_36 == 0x67)
 * writes 0x80/0x00.  bit2 is not a control bit at all: it reads back 0x07
 * on every part after reset, so the 0x84 form leaves bit2 set and only
 * looks like it "took".  The vendor sc8547a driver writes 0x80/0x00
 * (oplus_sc8547a.c:545), the sc8547 driver writes 0x84/0x04
 * (oplus_sc8547.c:492).
 */
#define SC8547_CHG_EN_ON	SC8547_CHG_EN
#define SC8547_CHG_EN_CFG	BIT(6)	/* self-clearing RESET, not a config bit */
/* Watchdog row stock writes while the pump runs (REG_09 = 0x13: WD 1000 ms,
 * IBUS_UCP rise masked).  The chip disables the pump when it expires, so the
 * worker rewrites it every 500 ms while chg_en is set. */
#define SC8547_WD_ROW		0x13
#define SC8547_VOOC_WD_ROW	0x93
#define SC8547_CHG_EN_OFF	0x00
#define SC8547_REG_RESET_MASK	BIT(6)
#define SC8547_REG_RESET_SHIFT	6
#define SC8547_NO_REG_RESET	0
#define SC8547_RESET_REG	1
/* REG_08 SS_TIMEOUT */
#define SC8547_SS_TIMEOUT_SET_MASK	GENMASK(7, 5)
#define SC8547_SS_TIMEOUT_SET_SHIFT	5
#define SC8547_SS_TIMEOUT_DISABLE	0
#define SC8547_SS_TIMEOUT_81920MS	7
#define SC8547_REG_TIMEOUT_DIS_MASK	BIT(4)
#define SC8547_VOUT_OVP_DIS_MASK	BIT(3)
#define SC8547_VBUS_PD_EN_MASK	BIT(1)
/* REG_09 */
#define SC8547_IBUS_UCP_RISE_FLAG_MASK	BIT(5)
#define SC8547_IBUS_UCP_RISE_MASK_MASK	BIT(4)
#define SC8547_IBUS_UCP_RISE_MASK_SHIFT	4
#define SC8547_WATCHDOG_MASK	GENMASK(2, 0)
#define SC8547_WATCHDOG_SHIFT	0
#define SC8547_WATCHDOG_DIS	0
#define SC8547_WATCHDOG_1S	3
/* REG_0F interrupt flag */
#define SC8547_VOUT_OVP_FLAG_MASK	BIT(7)
#define SC8547_VBAT_OVP_FLAG_MASK	BIT(6)
#define SC8547_IBAT_OCP_FLAG_MASK	BIT(5)
#define SC8547_VBUS_OVP_FLAG_MASK	BIT(4)
#define SC8547_IBUS_OCP_FLAG_MASK	BIT(3)
#define SC8547_IBUS_UCP_FALL_FLAG_MASK	BIT(2)
#define SC8547_ADAPTER_INSERT_FLAG_MASK BIT(1)
#define SC8547_VBAT_INSERT_FLAG_MASK	BIT(0)
/* REG_11 */
#define SC8547_ADC_EN		BIT(7)
#define SC8547_ADC_DONE_FLAG_MASK	BIT(1)
/* UCP timing selectors (OPLUS_SC8547A_UCP_*) */
#define SC8547_UCP_100MS	0x30
#define SC8547_UCP_5MS		0x10

/*
 * ADC least-significant-bit scalings.  Kept deliberately UNPARENTHESISED like
 * the vendor header so that `raw * SC8547_IBUS_ADC_LSB` expands to
 * `(raw * 1875) / 1000` (integer math with the right precedence).  Do not add
 * parentheses around the fractions.
 */
#define SC8547_IBUS_POL_H_MASK	0x0F
#define SC8547_IBUS_ADC_LSB	1875 / 1000	/* ichg, mA  */
#define SC8547_VBUS_POL_H_MASK	0x0F
#define SC8547_VBUS_ADC_LSB	375 / 100	/* vbus, mV */
#define SC8547_VAC_POL_H_MASK	0x0F
#define SC8547_VAC_ADC_LSB	5		/* vac, mV  */
#define SC8547_VOUT_POL_H_MASK	0x0F
#define SC8547_VOUT_ADC_LSB	125 / 100	/* vsys, mV */
#define SC8547_VBAT_POL_H_MASK	0x0F
#define SC8547_VBAT_ADC_LSB	125 / 100	/* vbat, mV */

#define SC8547_DEFAULT_OCP_REG	0x0b
/*
 * SVOOC row of the stock SC8547A hw_setting (disassembly 0x195a1c):
 * REG_05 = 0x10 | (ocp_reg & 0xf), with ocp_reg = 0x0b from DT -> 0x1b,
 * i.e. 3.6 A (1200 + 11 * 300).  The SC8547D driver uses 0x20 | ocp_reg
 * instead; what bit4 and bit5 do is not documented, so both the base and the
 * code are kept exactly as the stock writes them.  (0x0f / 0x2f came from
 * the iceland reference, which is a different board and does not apply.)
 */
#define SC8547_SVOOC_OCP_BASE	0x10
#define SC8547_SVOOC_OCP_REG	SC8547_DEFAULT_OCP_REG
#define SC8547_DEFAULT_OVP_REG	0x36

#define I2C_ERR_REPORT_NUM	10

/* charge-pump operating modes (debugfs `mode` write) */
enum opd_sc8547_mode {
	MODE_INIT,	/* sc8547_init_device baseline */
	MODE_RESET,	/* sc8547_reset_voocphy teardown */
	MODE_REACTIVE,	/* sc8547_reactive_voocphy (re-arm DPDM+handshake) */
	MODE_SVOOC,	/* 67W SuperVOOC */
	MODE_VOOC,	/* VOOC (legacy) */
	MODE_5V2A,	/* 5V/2A fallback (CP off) */
	MODE_PDQC,	/* PD/QC passthrough (CP off) */
	MODE_MAX,
};

/* VOOC handshake state (debugfs `vooc`) */
enum opd_sc8547_hs {
	HS_IDLE,
	HS_WAIT,
	HS_SUCCESS,
	HS_FAIL,
};

struct opd_sc8547 {
	struct i2c_client *client;
	int irq;		/* pump INTB (EINT9 / GPIO40), 0 = poll only */
	struct mutex lock;	/* serialises all I2C access */
	struct mutex vooc_lock;	/* sessions, threaded IRQ, work and debugfs */
	struct dentry *dbg_dir;
	u32 ocp_reg;
	u32 ovp_reg;
	int i2c_err_num;
	bool err_reported;
	/* cached telemetry (updated by opd_sc8547_update_data) */
	int cp_ichg;
	int cp_vbus;
	int cp_vbat;
	int cp_vac;
	int cp_vsys;
	u8 int_flag;
	u8 cp_status;		/* REG_06: b2 switching, b4/b5 vbus error */
	u16 adapter_info;	/* REG_2E/2F RX word from charger (negotiation) */
	bool chg_en;		/* REG_07 bit7 charge-pump enable state */
	/* current/voltage control loop (vendor adjust_curr equivalent) */
	bool cur_loop_active;	/* adapter is in the boosted regime */
	u8 cur_req;		/* current actually requested, 100 mA units */
	unsigned long cur_ts;	/* last ramp step */
	int cur_vbus_max;	/* worst VBUS seen in this step */
	u8 cur_steps;		/* ramp steps taken (debugfs) */
	/* Phase 3: DPDM routing (GPIO115/134) + VOOC handshake */
	struct gpio_desc *dpdm_switch1;	/* GPIO115 D+/D- mux to CP */
	struct gpio_desc *switch_ctrl;	/* GPIO134 companion switch */
	int hs_state;			/* enum opd_sc8547_hs */
	bool protocol_on;		/* VOOC handshake armed */
	bool suspended;			/* system sleep in progress */
	/* Phase 4: VOOC negotiation state machine (adapter command loop) */
	struct delayed_work vooc_work;	/* polls REG_2E for adapter frames */
	u8 vooc_tx_buff[2];		/* TX frame: tx[0] bits3-7, tx[1] bits0-1 */
	u8 vooc_adapter_type;		/* ADAPTER_TYPE_* */
	u8 vooc_head;			/* inverted frame head stamped on TX */
	bool vooc_move_head;		/* move-head frame variant */
	u8 vooc_adapter_mesg;		/* last adapter command received */
	u8 vooc_next_cmd;		/* expected next adapter command */
	u8 vooc_vbus_status;		/* VOOC_VBUS_LOW/NORMAL/HIGH */
	u8 vooc_isvbus_n;		/* IS_VUBS_OK frames since the last other one */
	u8 vooc_last_rx;		/* last RX data byte (de-dup) */
	u8 vooc_current_expect;		/* requested charge-current code */
	unsigned long vooc_idle_ts;	/* first sample of an enabled pump with no ibus */
	u16 vooc_idle_events;		/* parked-rail observations this cable session */
	bool vooc_fastchg_allow;	/* answer ASK_FASTCHG_ORNOT with allow */
	bool vooc_negotiating;		/* state machine armed */
	bool vooc_main_suspended;	/* MT6375 CHG_EN held off for the pump */
	bool vooc_stop_pending;	/* retry a failed shutdown before re-arming */
	bool vooc_wait_probe;	/* discard a broken exchange until a fresh probe */
	u8 vooc_grant_type;	/* profile of the last configured grant */
	u8 vooc_pending_rx[2];	/* read-to-clear RX seen by the TX retry loop */
	/* r8: vendor-faithful negotiation state (oplus_ap_voocphy.c) */
	u8 vooc_detect_count;		/* adapter_model_detect_count (VOOC3 probe) */
	bool vooc_ask_vooc3_detect;	/* VOOC3-vs-VOOC2 probe armed */
	bool vooc_ask_vol_again;	/* high-SOC GET_BATT_VOL first reply sent */
	u8 vooc_head_err_count;		/* unknown-head error counter */
	u8 vooc_vbatt_err_count;	/* vbus/vbatt sanity error counter */
	bool vooc_start_valid_frame;	/* FIRST_FRAME (0xa8) gate passed */
	u8 vooc_ignore_count;		/* ignored abnormal first frames */
	u32 vooc_tx_fail_count;		/* TXDATA_WR_FAIL occurrences */
	u32 vooc_tx_done_count;		/* TXDATA_DONE occurrences */
	u32 vooc_irq_count;		/* pump INTB entries (0 = pin silent) */
	unsigned long vooc_irq_ts;	/* last observed INTB entry */
	unsigned long vooc_last_frame_ts;	/* last received protocol frame */
	unsigned long vooc_telemetry_ts;	/* last complete, valid ADC/status read */
	unsigned long vooc_progress_ts;	/* last protocol phase progress */
	unsigned long vooc_switch_ts;	/* grant or last confirmed conversion */
	u32 vooc_adv_count;		/* frames that moved past ASK_FASTCHG */
	u32 vooc_seq_mismatch;		/* out-of-sequence adapter frames seen */
	u8 vooc_vooc30_frames;		/* VOOC3-head ASK_FASTCHG count */
	/* battery state for the SOC-dependent current request */
	struct power_supply *vooc_batt_psy;
	struct power_supply *usb_psy;
	struct notifier_block vbus_nb;
	bool vbus_nb_registered;
	bool vbus_online;
	unsigned long vbus_offline_ts;	/* jiffies when ONLINE last went low */
	unsigned int vbus_attach_count;
	int vooc_soc;			/* last known SOC%, <=0 unknown */
	u8 vooc_soc_div;
	/* SVOOC/VOOC30 identification handshake */
	u8 vooc_rand_l;			/* 7-bit nonce, low half */
	u8 vooc_rand_h;			/* 7-bit nonce, high half */
	u16 vooc_code_local;
	u16 vooc_code_echo;
	u8 vooc_code_idl;		/* (h << 9) | (l << 1) */
	u8 vooc_code_present_l;		/* current code nibble pair to send */
	u8 vooc_code_present_h;
	u8 vooc_code_next_l;		/* next-round code */
	u8 vooc_code_next_h;
	u16 vooc_code_far;		/* code echoed back by the adapter */
	u8 vooc_check_count;		/* adapter_check_cmmu_count */
	u8 vooc_check_raw[5];		/* raw bytes of the echo frames, in order */
	u8 vooc_check_n;
	u8 vooc_ask_check_count;	/* identification retries left */
	bool vooc_check_ok;		/* adapter identity verified */
	bool vooc_restart_pending;	/* deferred attach or recovery */
	u8 vooc_need_change_current;	/* GET_BATT_VOL magic "change current" */
	unsigned long chg_en_ts;	/* last CHG_EN arm attempt */
	u8 boost_restarts;	/* watchdog restarts on this attachment */
	bool chg_arm_pending;	/* REG_07=0x80 written, latch not yet judged */
	bool vooc_parked;	/* adapter parked the rail, main charger owns it */
	unsigned long vooc_park_ts;	/* jiffies when the rail was parked */
	unsigned long vooc_vbus_gap_ts; /* jiffies when a parked rail lost VBUS */
	bool vooc_retiring;	/* high-SOC exit staged, current already lowered */
	bool vooc_retired;	/* retired for this attach, no re-handshake */
	bool vooc_denied;	/* SVOOC refused by policy for this attach */
	unsigned long vooc_retire_ts;	/* stage-1 entry of the high-SOC exit */
	u16 vooc_vbus_peak;	/* highest rail seen while demanding a step */
	unsigned long vooc_vbus_peak_ts;	/* when it last rose by 40 mV */
	bool cp_seq_done;	/* vendor cp_enable() pre-programming done */
	unsigned long chg_arm_ts;	/* time of that write */
	u8 chg_fail_count;	/* consecutive failed latch verdicts (backoff) */
	unsigned long wd_ts;	/* last chip-watchdog feed while the pump runs */
	unsigned long vooc_health_ts;	/* last independent pump/ADC check */
	unsigned long stat_ts;	/* last once-a-second status line while pumping */
	bool vooc_batt_sys_finished;	/* ask_bat_model exchange completed */
	bool vooc_rand_start;		/* identification armed by ASK_FASTCHG */
	bool vooc_ident_seen;		/* adapter already asked IDENTIFICATION */
	u8 vooc_ask_cmd;		/* sticky request dispatcher (0xF1 phase) */
	ktime_t vooc_frame_ts;		/* time the last frame was read */
	ktime_t vooc_send_ts;		/* entry of the reply build, for TX latency */
	u8 vooc_model_count;		/* adapter model nibble exchange */
	u8 vooc_model_ver;		/* adapter model version */
	u8 vooc_batt_sys;		/* battery-sys curve rows left */
};

/* ------------------------------------------------------------------ */
/* I2C access layer (mutex-guarded i2c_smbus, vendor-faithful)        */
/* ------------------------------------------------------------------ */

static void opd_sc8547_i2c_error(struct opd_sc8547 *sc, bool happen)
{
	if (!sc)
		return;
	if (happen) {
		sc->i2c_err_num++;
		if (sc->i2c_err_num >= I2C_ERR_REPORT_NUM && !sc->err_reported) {
			dev_err(&sc->client->dev,
				"%d consecutive I2C errors\n", sc->i2c_err_num);
			sc->err_reported = true;
		}
	} else {
		sc->i2c_err_num = 0;
		sc->err_reported = false;
	}
}

static int __read_byte(struct i2c_client *client, u8 reg, u8 *data)
{
	int ret = i2c_smbus_read_byte_data(client, reg);

	if (ret < 0)
		return ret;
	*data = (u8)ret;
	return 0;
}

static int __write_byte(struct i2c_client *client, u8 reg, u8 val)
{
	return i2c_smbus_write_byte_data(client, reg, val);
}

static int opd_sc8547_read_byte(struct opd_sc8547 *sc, u8 reg, u8 *data)
{
	int ret;

	mutex_lock(&sc->lock);
	ret = __read_byte(sc->client, reg, data);
	opd_sc8547_i2c_error(sc, ret < 0);
	mutex_unlock(&sc->lock);
	return ret;
}

static int opd_sc8547_write_byte(struct opd_sc8547 *sc, u8 reg, u8 val)
{
	int ret;

	mutex_lock(&sc->lock);
	ret = __write_byte(sc->client, reg, val);
	opd_sc8547_i2c_error(sc, ret < 0);
	mutex_unlock(&sc->lock);
	return ret;
}

static int opd_sc8547_update_bits(struct opd_sc8547 *sc, u8 reg, u8 mask,
				  u8 val)
{
	u8 tmp;
	int ret;

	mutex_lock(&sc->lock);
	ret = __read_byte(sc->client, reg, &tmp);
	if (ret)
		goto out;
	tmp = (tmp & ~mask) | (val & mask);
	ret = __write_byte(sc->client, reg, tmp);
out:
	mutex_unlock(&sc->lock);
	return ret;
}

static int opd_sc8547_write_word(struct opd_sc8547 *sc, u8 reg, u16 val)
{
	int ret;

	mutex_lock(&sc->lock);
	ret = i2c_smbus_write_word_data(sc->client, reg, val);
	opd_sc8547_i2c_error(sc, ret < 0);
	mutex_unlock(&sc->lock);
	return ret;
}

static int opd_sc8547_read_block(struct opd_sc8547 *sc, u8 reg, u8 *buf,
				 u8 len)
{
	int ret;

	mutex_lock(&sc->lock);
	ret = i2c_smbus_read_i2c_block_data(sc->client, reg, len, buf);
	if (ret >= 0 && ret != len)
		ret = -EIO;
	opd_sc8547_i2c_error(sc, ret < 0);
	mutex_unlock(&sc->lock);
	return ret;
}

/* REG_07 reads 0x00 for ~45 ms after the enable; do not treat that as off */
#define VOOC_CHG_EN_GRACE_MS		500

/* ------------------------------------------------------------------ */
/* charge-pump control primitives                                     */
/* ------------------------------------------------------------------ */

static int opd_sc8547_reg_reset(struct opd_sc8547 *sc, bool enable)
{
	u8 val = enable ? SC8547_RESET_REG : SC8547_NO_REG_RESET;

	return opd_sc8547_update_bits(sc, SC8547_REG_07,
				      SC8547_REG_RESET_MASK,
				      val << SC8547_REG_RESET_SHIFT);
}

static int opd_sc8547_set_chg_enable(struct opd_sc8547 *sc, bool enable)
{
	return opd_sc8547_write_byte(sc, SC8547_REG_07,
				     enable ? SC8547_CHG_EN_ON : SC8547_CHG_EN_OFF);
}

/* Force VAC_OK (REG_0C bit1) is NOT part of the VOOC path.  Only the UFCS
 * entry (oplus_hal_sc8547a.c sc8547a_cp_enable()) writes it; the VOOC entry
 * (voocphy/phy/oplus_sc8547.c sc8547_voocphy_set_chg_enable()) is the single
 * REG_07 write below, and the reference driver that runs this hardware
 * (iceland vooc_logic.h) never touches REG_0C either.  Kept only as a manual
 * debugfs poke; the bit reads back clear because it self-clears after one
 * forced validation, so a readback of 0x04 is not a fault.
 */
static int opd_sc8547_force_vac_ok(struct opd_sc8547 *sc)
{
	return opd_sc8547_write_byte(sc, SC8547_REG_0C,
				      SC8547_CTRL4_FORCE_VAC_OK);
}

/* Keep the separate UFCS experiment confined to manual debugfs tests.
 * VOOC uses the grant's register table and only toggles REG_07.
 */
static int opd_sc8547_debug_pump_arm(struct opd_sc8547 *sc)
{
	int ret;

	/*
	 * Vendor sc8547a_cp_enable() (ufcs_ic/oplus_hal_sc8547a.c:2113-2160)
	 * uses a separate setup and VAC_OK force before enabling the pump.
	 * Its necessity for VOOC has not been established on this board.
	 */
	if (!sc->cp_seq_done) {
		opd_sc8547_write_byte(sc, SC8547_REG_02, 0x01);	/* VAC_OVP 12V */
		opd_sc8547_write_byte(sc, SC8547_REG_04, 0x71);	/* VBUS_OVP 12V */
		opd_sc8547_write_byte(sc, SC8547_REG_05, 0xcf);	/* IBUS_OCP 5.7A, UCP off */
		opd_sc8547_update_bits(sc, SC8547_REG_08, 0xe0, 0x00);	/* SS timeout off */
		opd_sc8547_write_byte(sc, SC8547_REG_09, 0x10);	/* watchdog off */
		opd_sc8547_write_byte(sc, SC8547_REG_11, 0x80);	/* ADC on */
		opd_sc8547_write_byte(sc, SC8547_REG_0D, 0x70);	/* PMID2OUT OVP/UVP */
		opd_sc8547_write_byte(sc, SC8547_REG_0C, 0x02);	/* force VAC_OK */
		msleep(50);					/* vendor: 50ms */
		sc->cp_seq_done = true;
	}
	sc->wd_ts = jiffies;
	ret = opd_sc8547_set_chg_enable(sc, true);
	return ret;
}

/* Read the two registers that decide whether the pump is really running.
 * REG_07 bit7 is the latched enable; REG_06 bit2 is the converter switching.
 * Neither is meaningful before the grace period has elapsed.
 */
static int opd_sc8547_pump_check(struct opd_sc8547 *sc, u8 *reg07, u8 *reg06)
{
	int ret = 0;

	if (reg07) {
		*reg07 = 0;
		ret = opd_sc8547_read_byte(sc, SC8547_REG_07, reg07);
		if (ret)
			return ret;
	}
	if (reg06) {
		*reg06 = 0;
		ret = opd_sc8547_read_byte(sc, SC8547_REG_06, reg06);
	}
	return ret;
}

/* Blocking arm-then-verify, for process context only (debugfs).  The polling
 * path uses pump_arm()/pump_check() separately so the worker never sleeps.
 */
static int opd_sc8547_pump_start(struct opd_sc8547 *sc, u8 *reg07, u8 *reg06)
{
	int ret = opd_sc8547_debug_pump_arm(sc);

	if (ret < 0)
		return ret;
	msleep(VOOC_CHG_EN_GRACE_MS);
	return opd_sc8547_pump_check(sc, reg07, reg06);
}

static int opd_sc8547_set_adc_enable(struct opd_sc8547 *sc, bool enable)
{
	return opd_sc8547_write_byte(sc, SC8547_REG_11,
				     enable ? SC8547_ADC_EN : 0x00);
}

static int opd_sc8547_send_handshake(struct opd_sc8547 *sc)
{
	return opd_sc8547_write_byte(sc, SC8547_REG_2B, 0x81);
}

/* ------------------------------------------------------------------ */
/* telemetry                                                           */
/* ------------------------------------------------------------------ */

static int opd_sc8547_get_cp_vac(struct opd_sc8547 *sc)
{
	u8 blk[2] = { 0 };
	int ret;

	ret = opd_sc8547_read_block(sc, SC8547_REG_17, blk, 2);
	if (ret < 0)
		return ret;
	return (((blk[0] & SC8547_VAC_POL_H_MASK) << 8) | blk[1]) *
	       SC8547_VAC_ADC_LSB;
}

/* refresh all telemetry + int_flag in one go (fewer I2C transactions) */
static int opd_sc8547_update_data(struct opd_sc8547 *sc)
{
	u8 blk[4] = { 0 };
	u8 data = 0;
	int ret;

	ret = opd_sc8547_read_byte(sc, SC8547_REG_0F, &data);
	if (ret < 0)
		return ret;
	/*
	 * REG_0F is read-to-clear, so a protection that trips between two polls
	 * would otherwise be gone before anyone looked.  Log every new non-zero
	 * value: that is the only place the chip says which of its own protections
	 * fired (VOUT_OVP / VBAT_OVP / IBAT_OCP / VBUS_OVP / IBUS_OCP / UCP).
	 */
	if (data && data != sc->int_flag)
		dev_info_ratelimited(&sc->client->dev,
				      "vooc: int_flag 0x%02x (vout_ovp=%d vbat_ovp=%d ibat_ocp=%d vbus_ovp=%d ibus_ocp=%d ibus_ucp=%d vbus=%dmV vbat=%dmV ichg=%dmA chg_en=%d)\n",
				      data, !!(data & SC8547_VOUT_OVP_FLAG_MASK),
				      !!(data & SC8547_VBAT_OVP_FLAG_MASK),
				      !!(data & SC8547_IBAT_OCP_FLAG_MASK),
				      !!(data & SC8547_VBUS_OVP_FLAG_MASK),
				      !!(data & SC8547_IBUS_OCP_FLAG_MASK),
				      !!(data & SC8547_IBUS_UCP_FALL_FLAG_MASK),
				      sc->cp_vbus, sc->cp_vbat, sc->cp_ichg, sc->chg_en);
	sc->int_flag = data;

	/* Never re-read the read-to-clear REG_2E here. A cached enable is
	 * not evidence of switching: both status registers must be fresh.
	 */
	ret = opd_sc8547_pump_check(sc, &data, &sc->cp_status);
	if (ret)
		return ret;
	sc->chg_en = (data & SC8547_CHG_EN) &&
		     (sc->cp_status & SC8547_CP_SWITCHING_STAT);

	/* refresh the SOC every 10th poll (drives the current request) */
	if (sc->vooc_batt_psy && !(sc->vooc_soc_div++ % 10)) {
		union power_supply_propval val = { 0 };

		if (power_supply_get_property(sc->vooc_batt_psy,
					      POWER_SUPPLY_PROP_CAPACITY, &val) == 0)
			sc->vooc_soc = val.intval;
	}

	ret = opd_sc8547_read_block(sc, SC8547_REG_19, blk, 4);
	if (ret < 0)
		return ret;
	sc->cp_vsys = ((blk[0] << 8) | blk[1]) * SC8547_VOUT_ADC_LSB;
	sc->cp_vbat = ((blk[2] << 8) | blk[3]) * SC8547_VBAT_ADC_LSB;

	ret = opd_sc8547_read_block(sc, SC8547_REG_13, blk, 4);
	if (ret < 0)
		return ret;
	sc->cp_ichg = ((blk[0] << 8) | blk[1]) * SC8547_IBUS_ADC_LSB;
	sc->cp_vbus = (((blk[2] & SC8547_VBUS_POL_H_MASK) << 8) | blk[3]) *
		      SC8547_VBUS_ADC_LSB;

	/* VAC is diagnostic only; do not report an old sample on error. */
	ret = opd_sc8547_get_cp_vac(sc);
	sc->cp_vac = ret < 0 ? 0 : ret;
	sc->vooc_telemetry_ts = jiffies;
	return 0;
}

/*
 * VBUS_OVP as REG_04 straight: b7 disables it, otherwise the threshold is
 * 6000 + 50*c mV, so 0x50 (the vendor value) is exactly 10.0 V.  The
 * SuperVOOC rail does not stop at 10 V - a 4.0 V battery already asks for
 * 8.2 V and the adapter overshoots to 10.8 V while it steps - so the stock
 * 10.0 V limit trips the moment the pump is closed.  Measured 2026-12-12:
 * REG_04 was 0x50 while the rail sat at 10837 mV, the pump switched for
 * ~0.7 s (REG_06 bit2=1, VBUS pulled to 8188 mV) and then shut off with the
 * rail bouncing back to 10.8 V, which is an input OVP, not the watchdog.
 * 0x70 = 11.6 V leaves room for the 11 V ceiling.
 */
static int opd_vooc_vbus_ovp = 0x70;
module_param(opd_vooc_vbus_ovp, int, 0644);
MODULE_PARM_DESC(opd_vooc_vbus_ovp,
		 "REG_04 VBUS_OVP code (6000+50*c mV, b7 disables), default 0x70 = 11.6V");

/* ------------------------------------------------------------------ */
/* mode register tables (ported from vendor sc8547_*_hw_setting)      */
/* ------------------------------------------------------------------ */

struct opd_sc8547_regval {
	u8 reg;
	u8 val;
};

static int opd_sc8547_write_table(struct opd_sc8547 *sc,
				  const struct opd_sc8547_regval *table,
				  size_t count)
{
	size_t i;
	int ret;

	for (i = 0; i < count; i++) {
		ret = opd_sc8547_write_byte(sc, table[i].reg, table[i].val);
		if (ret)
			return ret;
	}
	return 0;
}

static int opd_sc8547_init_device(struct opd_sc8547 *sc)
{
	const struct opd_sc8547_regval init[] = {
		{ SC8547_REG_11, 0x00 },
		{ SC8547_REG_02, 0x01 },
		{ SC8547_REG_04, opd_vooc_vbus_ovp },
		{ SC8547_REG_00, 0x20 | (sc->ovp_reg & 0x1f) },
		{ SC8547_REG_05, 0x10 | (sc->ocp_reg & 0xf) },
		{ SC8547_REG_01, 0xbf },
		{ SC8547_REG_2B, 0x00 },
		{ SC8547_REG_3A, 0x60 },
	};
	int ret;

	ret = opd_sc8547_write_table(sc, init, ARRAY_SIZE(init));
	if (ret)
		return ret;
	ret = opd_sc8547_update_bits(sc, SC8547_REG_09,
				     SC8547_IBUS_UCP_RISE_MASK_MASK,
				     1 << SC8547_IBUS_UCP_RISE_MASK_SHIFT);
	if (ret)
		return ret;
	ret = opd_sc8547_write_byte(sc, SC8547_REG_10, 0x02);
	if (ret)
		return ret;
	return opd_sc8547_write_byte(sc, SC8547A_ADDR_OTG_EN, 0x04);
}

static int opd_sc8547_reset_voocphy(struct opd_sc8547 *sc)
{
	u8 reg_data;

	opd_sc8547_set_chg_enable(sc, false);		/* mos off */
	opd_sc8547_update_bits(sc, SC8547_REG_09, SC8547_WATCHDOG_MASK,
			       SC8547_WATCHDOG_DIS);
	reg_data = 0x20 | (sc->ovp_reg & 0x1f);
	opd_sc8547_write_byte(sc, SC8547_REG_00, reg_data);
	opd_sc8547_write_byte(sc, SC8547_REG_02, 0x01);
	opd_sc8547_write_byte(sc, SC8547_REG_04, (u8)opd_vooc_vbus_ovp);
	reg_data = 0x10 | (sc->ocp_reg & 0xf);
	opd_sc8547_write_byte(sc, SC8547_REG_05, reg_data);
	opd_sc8547_write_byte(sc, SC8547_REG_11, 0x00);
	opd_sc8547_write_byte(sc, SC8547_REG_2C, 0x00);	/* clear tx */
	opd_sc8547_write_byte(sc, SC8547_REG_2D, 0x00);
	opd_sc8547_write_byte(sc, SC8547_REG_30, 0x7f);	/* disable vooc irq */
	opd_sc8547_write_byte(sc, SC8547_REG_21, 0xc0);	/* D+ HiZ */
	opd_sc8547_write_byte(sc, SC8547_REG_2B, 0x00);	/* disable vooc */
	opd_sc8547_write_word(sc, SC8547_REG_31, 0x0);
	opd_sc8547_write_byte(sc, SC8547_REG_10, 0x02);	/* mask insert irq */
	opd_sc8547_write_byte(sc, SC8547A_ADDR_OTG_EN, 0x04);
	/*
	 * The vendor's sc8547a set_sstimeout_ucp_enable() is a no-op on this
	 * board: it returns -EINVAL unless chip->fcl_support, and the stock
	 * OPD2407 DTB carries no oplus,fcl_support property (of_property_read_bool
	 * in oplus_gauge_fcl_curves_init), so fcl.support is false.  Stock
	 * therefore never writes REG_08 and leaves UCP at the REG_05 table value
	 * (enabled, 5 ms fall deglitch).  Match that: do not program an 81.92 s
	 * soft-start timeout the vendor never asks for here.
	 */
	return 0;
}

static int opd_sc8547_reactive_voocphy(struct opd_sc8547 *sc)
{
	u8 value;

	opd_sc8547_write_word(sc, SC8547_REG_31, 0x0);
	opd_sc8547_read_byte(sc, SC8547_REG_3A, &value);
	opd_sc8547_write_byte(sc, SC8547_REG_3A, value | (3 << 5));
	opd_sc8547_write_byte(sc, SC8547_REG_21, 0x21);	/* dpdm on */
	opd_sc8547_write_byte(sc, SC8547_REG_22, 0x00);
	opd_sc8547_write_byte(sc, SC8547_REG_33, 0xd1);	/* Loose_det */
	opd_sc8547_write_byte(sc, SC8547_REG_2C, 0x00);
	opd_sc8547_write_byte(sc, SC8547_REG_2D, 0x00);
	opd_sc8547_write_byte(sc, SC8547_REG_30, 0x05);
	return opd_sc8547_send_handshake(sc);
}

static int opd_sc8547_init_vooc(struct opd_sc8547 *sc)
{
	static const struct opd_sc8547_regval phy[] = {
		{ SC8547_REG_21, 0x21 },
		{ SC8547_REG_22, 0x00 },
		{ SC8547_REG_33, 0xd1 },
		{ SC8547_REG_30, 0x05 },
	};
	int ret;

	ret = opd_sc8547_reg_reset(sc, true);
	if (ret)
		return ret;
	ret = opd_sc8547_init_device(sc);
	if (ret)
		return ret;
	ret = opd_sc8547_write_word(sc, SC8547_REG_31, 0);
	if (ret)
		return ret;
	ret = opd_sc8547_update_bits(sc, SC8547_REG_3A, BIT(6), BIT(6));
	if (ret)
		return ret;
	return opd_sc8547_write_table(sc, phy, ARRAY_SIZE(phy));
}

/* OPD2407 has no oplus,fcl_support. The vendor leaves SS and UCP alone. */
static int opd_sc8547_svooc_hw_setting(struct opd_sc8547 *sc)
{
	const struct opd_sc8547_regval table[] = {
		{ SC8547_REG_02, 0x01 },
		{ SC8547_REG_04, opd_vooc_vbus_ovp },
		{ SC8547_REG_05, SC8547_SVOOC_OCP_BASE | SC8547_SVOOC_OCP_REG },
		{ SC8547_REG_09, SC8547_WD_ROW },
		{ SC8547_REG_11, SC8547_ADC_EN },
		{ SC8547_REG_0D, 0x70 },
		{ SC8547_REG_33, 0xd1 },
		{ SC8547_REG_34, 0x60 },
		{ SC8547_REG_3A, 0x60 },
	};

	return opd_sc8547_write_table(sc, table, ARRAY_SIZE(table));
}

static int opd_sc8547_vooc_hw_setting(struct opd_sc8547 *sc)
{
	const struct opd_sc8547_regval table[] = {
		{ SC8547_REG_02, 0x01 },
		{ SC8547_REG_04, opd_vooc_vbus_ovp },
		{ SC8547_REG_05, 0x1c },
		{ SC8547_REG_09, SC8547_VOOC_WD_ROW },
		{ SC8547_REG_11, SC8547_ADC_EN },
		{ SC8547_REG_33, 0xd1 },
		{ SC8547_REG_3A, 0x60 },
	};

	return opd_sc8547_write_table(sc, table, ARRAY_SIZE(table));
}

static int opd_sc8547_5v2a_hw_setting(struct opd_sc8547 *sc)
{
	opd_sc8547_write_byte(sc, SC8547_REG_02, 0x01);
	opd_sc8547_write_byte(sc, SC8547_REG_04, 0x50);
	opd_sc8547_write_byte(sc, SC8547_REG_07, SC8547_CHG_EN_OFF); /* CP off */
	opd_sc8547_write_byte(sc, SC8547_REG_09, 0x10);	/* WD disable */
	opd_sc8547_write_byte(sc, SC8547_REG_11, 0x00);
	opd_sc8547_write_byte(sc, SC8547_REG_2B, 0x00);
	return 0;
}

static int opd_sc8547_pdqc_hw_setting(struct opd_sc8547 *sc)
{
	opd_sc8547_write_byte(sc, SC8547_REG_00, 0x2e);
	opd_sc8547_write_byte(sc, SC8547_REG_02, 0x01);
	opd_sc8547_write_byte(sc, SC8547_REG_04, 0x50);
	opd_sc8547_write_byte(sc, SC8547_REG_07, SC8547_CHG_EN_OFF); /* CP off */
	opd_sc8547_write_byte(sc, SC8547_REG_09, 0x10);	/* WD disable */
	opd_sc8547_write_byte(sc, SC8547_REG_11, 0x00);
	opd_sc8547_write_byte(sc, SC8547_REG_2B, 0x00);
	return 0;
}

static int opd_sc8547_hw_setting(struct opd_sc8547 *sc,
				 enum opd_sc8547_mode mode)
{
	switch (mode) {
	case MODE_INIT:
		return opd_sc8547_init_device(sc);
	case MODE_RESET:
		return opd_sc8547_reset_voocphy(sc);
	case MODE_REACTIVE:
		return opd_sc8547_reactive_voocphy(sc);
	case MODE_SVOOC:
		return opd_sc8547_svooc_hw_setting(sc);
	case MODE_VOOC:
		return opd_sc8547_vooc_hw_setting(sc);
	case MODE_5V2A:
		return opd_sc8547_5v2a_hw_setting(sc);
	case MODE_PDQC:
		return opd_sc8547_pdqc_hw_setting(sc);
	default:
		return -EINVAL;
	}
}

/* ------------------------------------------------------------------ */
/* Phase 3: DPDM routing + VOOC handshake                             */
/* ------------------------------------------------------------------ */

static void opd_sc8547_set_dpdm_route(struct opd_sc8547 *sc, bool to_cp)
{
	/* both switches move together: low = AP side, high = CP/VOOC side */
	if (sc->dpdm_switch1)
		gpiod_set_value_cansleep(sc->dpdm_switch1, to_cp);
	if (sc->switch_ctrl)
		gpiod_set_value_cansleep(sc->switch_ctrl, to_cp);
}

/* ------------------------------------------------------------------ */
/* Phase 4: VOOC negotiation state machine                            */
/*                                                                     */
/* The SC8547A charge pump negotiates with the adapter over D+/D-:    */
/* the adapter sends command frames (read from REG_2E), and the driver */
/* answers each by building a 10-bit TX frame written to REG_2C.       */
/* send_handshake() only triggers the exchange; the command loop below */
/* drives it to a completed negotiation, after which the adapter raises */
/* VBUS. A delayed work item backs up the threaded IRQ on REG_2E.     */
/* ------------------------------------------------------------------ */

/*
 * REG_2E poll interval.  3 ms, not 20: with 20 ms the adapter's frames
 * (~160 ms apart) are still caught, but the replies miss the chip's TX
 * window often enough that the adapter keeps repeating ASK_FASTCHG and
 * never leaves cmd=0x04.  Measured 2026-12-11: 20 ms -> 0x04 loop,
 * 3 ms -> identification, adapter model, batt_sys and IS_VUBS_OK.
 */
#define VOOC_POLL_MS			3	/* REG_2E poll interval (ms) */
#define VOOC_RX_TIMEOUT_MS		5000	/* high-voltage RX silence (ms) */
#define VOOC_SWITCH_TIMEOUT_MS		5000	/* confirmed pump inactivity (ms) */
/*
 * A session whose pump is still converting and whose rail is still high is
 * allowed this long without a single adapter frame.  Measured 2026-12-13: the
 * adapter went silent for the full 5 s RX window three times while the pump
 * kept switching at 8.3-8.7 V and the rail still carried 0.6-0.7 A, and each
 * restart threw away a working session.  The 500 ms health sample in
 * opd_sc8547_vooc_health_tick() still guards the rail, ADC and chip watchdog.
 */
/*
 * Measured 2026-12-13 (OPD2407, 80 W adapter): after the boost is accepted the
 * adapter stops sending frames entirely and only keeps the rail up, so a
 * healthy session renegotiated every ~70 s (60 s silence plus the restart)
 * with the pump still converting the whole time.  Ten minutes is long enough
 * to ride out a normal charge and short enough to recover a truly wedged
 * link; the 500 ms health sample and REG_09 watchdog remain the real guards.
 */
#define VOOC_RX_HEALTHY_MS		600000

#define RXDATA_DONE_FLAG_MASK		0x02	/* vooc_flag bit1: new RX byte */
#define TXDATA_WR_FAIL_FLAG_MASK	0x08	/* vooc_flag bit3: txbuff write err */
#define TXDATA_DONE_FLAG_MASK		0x01	/* vooc_flag bit0: reply went out */

#define ADAPTER_TYPE_NONE		0
#define ADAPTER_TYPE_SVOOC		1
#define ADAPTER_TYPE_VOOC30		2
#define ADAPTER_TYPE_VOOC20		3

/* adapter commands (v2/voocphy/oplus_voocphy.h) */
#define VOOC_CMD_GET_BATT_VOL		0x01
#define VOOC_CMD_IS_VUBS_OK		0x02
#define VOOC_CMD_ASK_CURRENT_LEVEL	0x03
#define VOOC_CMD_ASK_FASTCHG_ORNOT	0x04
#define VOOC_CMD_TELL_MODEL		0x05
#define VOOC_CMD_ASK_POWER_BANK		0x06
#define VOOC_CMD_ASK_BAT_MODEL		0x0D
#define VOOC_CMD_IDENTIFICATION		0x0C
#define VOOC_CMD_ADAPTER_CHECK_COMMU_PROCESS	0xF1
#define VOOC_CMD_TELL_MODEL_PROCESS	0xF2
#define VOOC_CMD_ASK_BATT_SYS_PROCESS	0xF3
#define VOOC_CMD_UNKNOWN			0xFF	/* vendor VOOC_CMD_UNKNOW */

/* frame head / command bit fields */
#define VOOC_HEAD_MASK			0xE0
#define VOOC_HEAD_SHIFT			5
#define VOOC_MOVE_HEAD_MASK		0x70
#define VOOC_MOVE_HEAD_SHIFT		4
#define VOOC_INVERT_HEAD_MASK		0x07
#define SVOOC_HEAD			0x04
#define VOOC3_HEAD			0x03
#define VOOC2_HEAD			0x05
#define SVOOC_INVERT_HEAD		0x01
#define VOOC3_INVERT_HEAD		0x06
#define VOOC2_INVERT_HEAD		0x05
#define VOOC_MESG_READ_MASK		0x1E
#define VOOC_MESG_MOVE_READ_MASK	0x0F

/* TX bit fields (write_mesg_mask shifts by the mask's lowest set bit) */
#define TX0_DET_BIT3_TO_BIT7_MASK	0xF8
#define TX1_DET_BIT0_TO_BIT1_MASK	0x03
#define BIT_ACTIVE			0x1
#define BIT_SLEEP			0x0

/* circuit-R defaults per adapter type, single-CP ("else") case */
#define VOOC2_CIRCUIT_R_L_DEF		0x04
#define VOOC2_CIRCUIT_R_H_DEF		0x00
#define NO_VOOC2_CIRCUIT_R_L_DEF	0x06
#define NO_VOOC2_CIRCUIT_R_H_DEF	0x00
#define NO_VOOC3_CIRCUIT_R_L_DEF	0x0C
#define NO_VOOC3_CIRCUIT_R_H_DEF	0x00
/* parallel (dual charge-pump) signatures: the adapter only offers the 67W
 * SuperVOOC profile to a phone that reports two charge pumps.
 */
#define NO_VOOC2_CIRCUIT_PARALLEL_R_L_DEF	0x16
#define NO_VOOC2_CIRCUIT_PARALLEL_R_H_DEF	0x01

/* VBUS sanity thresholds (mV) */
#define VOOC_VBUS_LOW			0
#define VOOC_VBUS_NORMAL			1
#define VOOC_VBUS_HIGH			2
#define VOOC_VBUS_LOW_MARGIN		100
#define VOOC_VBUS_HIGH_MARGIN_DEF	200
/* Below this the pump is enabled but moving no charge (0.1 A). */
#define VOOC_CHG_MIN_MA		100
/* Report a parked rail while allowing the adapter's live session to recover. */
#define VOOC_IDLE_WARN_MS		3000
/* An adapter ends its parked rail by toggling the Type-C port: VBUS drops
 * and tcpm re-toggles for about a second before the rail returns.  Keep
 * the VOOC session and the DPDM route on the pump side through that gap;
 * only a rail that stays away longer than this is a real detach.
 */
#define VOOC_PARK_GAP_MS		3000
/* A denied stop hands DPDM back to the SoC; USB ONLINE can blink within
 * this window without the cable moving.  A shorter offline gap keeps the
 * refusal, a longer one is treated as a real unplug.
 */
#define VOOC_DENY_BLINK_MS		2000
/*
 * Un-parking needs proof the adapter is driving again.  Handing the battery
 * back to MT6375 lifts cp_ichg above VOOC_CHG_MIN_MA by itself, which used to
 * clear vooc_parked in the very next poll and re-arm the 5 s stall timer that
 * then tore the session down (measured 2026-12-14: "holding session" ->
 * "RX timeout" 40 ms apart).  A frame received after the park is that proof;
 * current alone is not.  The previous test compared the *age* of the last
 * frame against a 1 s window, so a rail parked in silence (last frame long
 * past) un-parked on the very next poll and took the same stall 6-17 ms
 * after "holding session" (measured 2026-12-14, limit 2.8 A run).  Compare
 * arrival times instead: vooc_last_frame_ts must be >= vooc_park_ts.
 */
/* The staged high-SOC exit asks for the minimum current, then waits this long
 * for the adapter to bring the rail down before the pump is switched off.
 */
#define VOOC_RETIRE_SETTLE_MS		600
#define VOOC_EXIT_SOC_HYST		3
/* Answer NORMAL if the rail has not risen for this long while we said LOW. */
#define VOOC_VBUS_PEAK_HOLD_MS		3000
/*
 * LOW asks the adapter for one more voltage step.  The vendor's 100 mV
 * (DEFUALT_VBUS_LOW) answered LOW on nearly every frame and walked the
 * adapter into the pump's VBAT_OVP trip (2026-12-12 16:59: 8.88 V held for
 * 11 s, then the chip cleared CHG_EN and the adapter fell back to 4.4 V).
 * The pump needs real headroom to move charge: 9.1 V into a 4.34 V battery
 * carried 1.8 A, 8.73 V carried 0.5 A and +63 mV read NORMAL, so the adapter
 * settled low and drew almost nothing.
 *
 * 2026-12-13 21:49 ABBA on the device (poll 1 ms, same session, 121 s each):
 * deadband 100 gave 3 adapter resets and +3 % capacity, deadband 50 gave 6
 * resets and +1 %.  The adapter regulates to 2*vbatt + 100 mV while we
 * report vbatt + 120 mV of headroom, so the steady-state diff is ~100 mV:
 * a larger deadband answers LOW on every frame and walks the adapter into
 * giving up, a smaller one answers NORMAL too early and the rail collapses.
 * The vendor default (DEFUALT_VBUS_LOW 100) is the fixed point; use it.
 */
static int opd_vooc_vbus_low_deadband = 100;
module_param(opd_vooc_vbus_low_deadband, int, 0644);
MODULE_PARM_DESC(opd_vooc_vbus_low_deadband,
		 "mV the rail may sit below 2*vbatt before answering LOW");

/*
 * There used to be a "boost hint" here that answered NORMAL while VBUS was
 * still ~5 V.  Measurement showed the opposite: answering LOW is exactly what
 * makes the adapter ramp VBUS 5.2 -> 8.0 V, and the collapse came from the
 * pump being toggled off, not from the LOW verdict.  Vendor diff-only logic
 * is in opd_sc8547_vooc_vbus_status().
 */

/* Voltage bounds for automatic pump arming. */
#define VOOC_CHG_EN_MIN_MV		7000
#define VOOC_CHG_EN_MAX_MV		11000
/* minimum spacing between two CHG_EN arm attempts */
#define VOOC_CHG_EN_RETRY_MS		100

/* battery-voltage encoding: vbatt = (mv - 3404) / 10, 7-bit */
#define VBATT_BASE_FOR_ADAPTER		3404
#define VBATT_DIV_FOR_ADAPTER		10
#define VBATT_MAX_FOR_ADAPTER		4654

/* Steer the adapter's VBUS target.  The adapter regulates VBUS to roughly
 * 2*reported_vbatt + ~100mV, but the 2:1 pump only converts when VBUS stays
 * below ~9.0V (above that its 2x output hits VBAT_OVP 4.65V and it stops).
 * Reporting a slightly high vbatt parks the adapter at 8.6-8.9V where the
 * pump can actually push several amps (I = (VBUS/2 - VBAT) / ~60mOhm).
 */
static int opd_vooc_vbatt_offset;
module_param(opd_vooc_vbatt_offset, int, 0644);
MODULE_PARM_DESC(opd_vooc_vbatt_offset,
		 "mV added to the vbatt reported to the adapter (steers VBUS)");

/* Direct VBUS steer: when non-zero, the vbatt reported to a boosting adapter
 * is derived from this target instead of the battery ADC, so the adapter
 * parks the rail here and the IS_VUBS_OK verdict agrees with it.
 */
static int opd_vooc_vbus_target_mv;
module_param(opd_vooc_vbus_target_mv, int, 0644);
MODULE_PARM_DESC(opd_vooc_vbus_target_mv,
		 "0 = steer by battery ADC, else target VBUS in mV");

/* Upper edge of the window the IS_VUBS_OK verdict calls NORMAL.
 *
 * Vendor uses 200mV (oplus_ap_voocphy.c:2478) because its adapter steps the
 * rail in small increments around the steering point.  This one overshoots:
 * asked to raise a LOW rail it lands at ~9.14V against a 8.81V steering point,
 * i.e. 330mV of diff.  With the 200mV edge that reads HIGH, the adapter backs
 * out of SVOOC altogether (measured 9.14V -> 4.4V in one step), so the pump is
 * never allowed to start even though the rail is inside its conversion
 * window.  That overshoot was measured against the *steered* reference,
 * which the detect no longer uses (see opd_sc8547_vooc_vbus_status());
 * against the raw battery the vendor 200 mV edge is the equilibrium the
 * adapter itself regulates to, so the default is back to 200.  Raise it at
 * runtime only to accept a target-mode overshoot.  The 2:1 pump tolerates
 * up to ~9.3V, beyond that its 4.65V output hits VBAT_OVP and the chip
 * clears CHG_EN by itself.
 */
static int opd_vooc_vbus_high_margin = VOOC_VBUS_HIGH_MARGIN_DEF;
module_param(opd_vooc_vbus_high_margin, int, 0644);
MODULE_PARM_DESC(opd_vooc_vbus_high_margin,
		 "mV above 2*vbatt that still counts as NORMAL (vendor 200)");

/* The adapter regulates VBUS ~= 2*reported_vbatt + 100mV. */
/*
 * The battery voltage we report to the adapter is not a measurement: the
 * adapter regulates VBUS to roughly 2x(reported) + 100mV, so this value is
 * the setpoint of the whole loop.  Reporting the bare VBAT parks VBUS at
 * 2xVBAT, i.e. at zero forward headroom for the pump, which is exactly the
 * 7.6-7.8V plateau seen on 12-10.  Report VBAT plus a headroom instead:
 * 120mV of headroom means ~2x120/45mOhm = 5A of available pump current.
 */
#define VOOC_VBATT_STEER_HEADROOM_MV	120

static s32 opd_vooc_steer_vbat(const struct opd_sc8547 *sc)
{
	if (opd_vooc_vbus_target_mv > 0)
		return (opd_vooc_vbus_target_mv - 100) / 2;
	return (s32)sc->cp_vbat + VOOC_VBATT_STEER_HEADROOM_MV +
	       opd_vooc_vbatt_offset;
}


/* requested charge-current code (tune per adapter / battery) */
#define SC8547_DEFAULT_CURRENT_EXPECT	0x28

/* individual TX bit masks (vendor oplus_voocphy.h) */
#define TX0_DET_BIT2_MASK		0x04	/* rail marker the stock replies always carry */
#define TX0_DET_BIT3_MASK		0x08
#define TX0_DET_BIT4_MASK		0x10
#define TX0_DET_BIT5_MASK		0x20
#define TX0_DET_BIT6_MASK		0x40
#define TX0_DET_BIT7_MASK		0x80

/* ap_allow_fastchg gate: ASK_FASTCHG reply carrying tx0 bit6 */
#define AP_ALLOW_FASTCHG		TX0_DET_BIT6_MASK

/* pre-data values written to REG_31 (vendor oplus_voocphy.h) */
#define IS_VUBS_OK_PREDATA_VOOC20	0xa002
#define IS_VUBS_OK_PREDATA_VOOC30	0xa001
#define IS_VUBS_OK_PREDATA_SVOOC	0x2002

/* vendor constants (oplus_ap_voocphy.c) */
#define VOOC_SOC_HIGH			75
#define NORMAL_VBUS_MIN		2000
/* lowest 5 V rail that still counts as a live adapter while the SVOOC allow
 * bit is decided: USB VBUS may be 5.0 V +/-5 % and sag under the main
 * charger's AICR limit, so a 5.0 V floor is wrong (a 5.0 V adapter that
 * reads 4.94 V at idle left the grant refused forever). */
#define SVOOC_ALLOW_VBUS_MIN_MV	4500
#define NORMAL_VBAT_MIN		2000
#define VBUS_VBATT_ERR_NUM		3
#define VOOC_FIRST_FRAME		0xA8
#define VOOC_FIRST_FRAME_SVOOC		0x88
#define VOOC_MAX_IGNORE		6
#define VOOC_HEAD_ERR_NUM		3
/* SVOOC/VOOC30 identification handshake (vendor ADAPTER_CHECK_COMMU_TIMES) */
#define ADAPTER_CHECK_COMMU_TIMES	6
#define ADAPTER_ASK_CHECK_COUNT		3
#define ADAPTER_MODEL_TIMES		3
#define BATT_SYS_ARRAY			6
#define BATT_SYS_VOL_CUR_PAIR		0x0C
#define TX0_DET_BIT3_TO_BIT6_MASK	0x78
#define TX0_DET_BIT4_MASK		0x10
#define GET_BATT_VOL_MV_BASE		3392
#define GET_BATT_VOL_MV_DIV		16
#define GET_BATT_VOL_MAX		61
#define GET_BATT_VOL_LOW_MV		3000

/* r8 tunables.  dual_cp: answer ASK_CURRENT_LEVEL with the 3.75A pattern
 * (vendor dunhuang has oplus_spec,voocphy_dual_cp_support); 0 answers
 * 3.0A (all-zero pattern, single-CP default).  batt_soc: battery SOC used
 * by the VOOC20 GET_BATT_VOL high-SOC first-reply special case.
 */
static int opd_vooc_dual_cp;
module_param(opd_vooc_dual_cp, int, 0644);
MODULE_PARM_DESC(opd_vooc_dual_cp,
		 "answer ASK_CURRENT_LEVEL 3.75A (dual CP) instead of 3.0A");

static int opd_vooc_batt_soc = 80;
module_param(opd_vooc_batt_soc, int, 0644);
MODULE_PARM_DESC(opd_vooc_batt_soc,
		 "battery SOC %% for the VOOC20 GET_BATT_VOL high-SOC path");

/* Coordinated high-SOC exit.  The adapter gives the boost up on its own once
 * the battery is nearly full (measured 2026-12-14: it dropped the rail to
 * ~2xVBAT with 20mA at 94-95% SOC, then tore the link down to 0V, which the
 * USB controller reports as a detach and re-enumerates).  Leaving the session
 * before that happens turns an adapter-side teardown into an orderly handover
 * to the main charger.  0 disables the exit.
 */
static int opd_vooc_exit_soc = 93;
module_param(opd_vooc_exit_soc, int, 0644);
MODULE_PARM_DESC(opd_vooc_exit_soc,
		 "retire the SVOOC session at this battery SOC %% (0 = never)");

/* Force the IS_VUBS_OK answer: -1 = vendor diff logic, 0 = LOW, 1 = NORMAL,
 * 2 = HIGH.  Default is the vendor diff logic: pinning it to NORMAL (the old
 * default) suppressed the LOW verdict that actually makes the adapter step
 * VBUS up from 5 V to 8 V.
 */
static int opd_vooc_force_vbus_st = -1;
module_param(opd_vooc_force_vbus_st, int, 0644);
MODULE_PARM_DESC(opd_vooc_force_vbus_st,
		 "IS_VUBS_OK answer: -1 vendor diff, 0 LOW, 1 NORMAL, 2 HIGH");

/* Automatic pump control and main charger handoff are opt-in. */
static int opd_vooc_auto_chg_en;
module_param(opd_vooc_auto_chg_en, int, 0644);
MODULE_PARM_DESC(opd_vooc_auto_chg_en,
		 "enable main charger handoff and automatic pump control after a grant");

/* GET_BATT_VOL: -1 = computed from the CP ADC, >=0 forces the 7-bit code.
 * Used to map how the adapter decodes the battery voltage it is told.
 */
/*
 * GET_BATT_VOL estimator: 0 = vendor rail-derived value, 1 = gauge plus
 * headroom (the long-standing behaviour).
 */
static int opd_vooc_batt_vol_mode;
module_param(opd_vooc_batt_vol_mode, int, 0644);
MODULE_PARM_DESC(opd_vooc_batt_vol_mode,
		 "GET_BATT_VOL: 0=vendor rail estimate, 1=gauge+headroom");

/*
 * Battery voltage to report to the adapter (oplus_ap_voocphy.c:3257-3288,
 * SVOOC without parallel or bidirect support).  The stock code does NOT send
 * the gauge reading: it derives the battery-node voltage from the rail under
 * the 2:1 pump assumption, cp_vbus/2 minus the drop across the pump and the
 * path.  At 5 V that lands near 2.5 V, i.e. below VBATT_BASE_FOR_ADAPTER, so
 * the phone answers "0" - the adapter's cue that the rail has to come up.
 * Reporting the raw gauge value instead (4060 mV) tells the adapter the rail
 * is already fine, which is why it kept asking for the battery voltage and
 * never stepped up.
 */
static s32 opd_sc8547_vooc_batt_vol_est(const struct opd_sc8547 *sc)
{
	if (opd_vooc_batt_vol_mode == 1)
		return opd_vooc_steer_vbat(sc);

	return (s32)(sc->cp_vbus / 2) -
	       ((s32)sc->cp_vsys - (s32)sc->cp_vbat) / 4 -
	       ((s32)sc->cp_ichg * 75) / 1000;
}


static int opd_vooc_force_vbatt = -1;
module_param(opd_vooc_force_vbatt, int, 0644);
MODULE_PARM_DESC(opd_vooc_force_vbatt,
		 "GET_BATT_VOL: -1 computed, else force the 7-bit vbatt code");

/* ASK_CURRENT_LEVEL: -1 = derive from opd_vooc_batt_soc, else force the
 * 7-bit current_expect (100 mA units).
 */
static int opd_vooc_force_cur_expect = -1;
module_param(opd_vooc_force_cur_expect, int, 0644);
MODULE_PARM_DESC(opd_vooc_force_cur_expect,
		 "ASK_CURRENT_LEVEL: -1 SOC scaled, else force current_expect");

/* REG_2E poll interval while negotiating.  The vendor runs off the VOOC-PHY
 * interrupt and answers within ~1 ms; a slow answer makes the adapter retry
 * the same command instead of committing to it.
 */
static int opd_vooc_poll_ms = 1;
module_param(opd_vooc_poll_ms, int, 0644);
MODULE_PARM_DESC(opd_vooc_poll_ms, "Fallback poll interval in ms (1-3, rounded to ticks); 20 ms with recent IRQs");

/*
 * Re-arm a reply until the chip confirms TXDATA_DONE (0 = old behaviour).
 * Only an experiment: a second landing write after a successful one would
 * put the same reply on the wire twice, which the adapter may treat as a
 * copycat.  Keep 0 unless measuring.
 */

/*
 * Delay between detecting the adapter's frame and writing the reply.
 * Measured 2026-12-12: a poll loop that answers immediately lands ~10% of
 * its writes, a slow one (20-35 ms per frame) lands ~50%, so the chip
 * accepts REG_2C later in the frame interval than right after RXDATA_DONE.
 * A fixed sleep lets the window be swept without changing the poll period.
 */
static int opd_vooc_tx_delay_ms;
module_param(opd_vooc_tx_delay_ms, int, 0644);
MODULE_PARM_DESC(opd_vooc_tx_delay_ms,
		 "sleep this many ms between frame detection and the reply");

static int opd_vooc_tx_retry = 3;
module_param(opd_vooc_tx_retry, int, 0644);
MODULE_PARM_DESC(opd_vooc_tx_retry, "re-arm a reply up to N times until TXDATA_DONE (default 3)");

/*
 * Spacing between those re-arms.  Measured 2026-12-11 23:42: a reply written
 * the instant the frame is read is dropped (TXDATA_WR_FAIL) on 36 of 37
 * frames at 1 ms polling, while a 20 ms poll cycle got 59 of 75 through, so
 * the chip does not accept the word until well after RXDATA_DONE; a few
 * millisecond-spaced blind re-writes land it instead of racing the slot.
 */
static int opd_vooc_tx_retry_us = 120;
module_param(opd_vooc_tx_retry_us, int, 0644);
MODULE_PARM_DESC(opd_vooc_tx_retry_us, "microseconds between reply re-arms (default 120)");

/* The elapsed time covers I2C writes and optional retry reads. Only
 * TXDATA_DONE provides evidence of a completed hardware transmission.
 */
static int opd_vooc_frame_log;
module_param(opd_vooc_frame_log, int, 0644);
MODULE_PARM_DESC(opd_vooc_frame_log, "1 = log frames and local TX processing time (default 0)");

static int opd_vooc_ask_mode = 1;
module_param(opd_vooc_ask_mode, int, 0644);
MODULE_PARM_DESC(opd_vooc_ask_mode,
		 "Compatibility parameter; both values use the phase-dependent SVOOC reply");

/*
 * Replay the phone's IS_VUBS_OK answers from the stock capture (17 frames,
 * iceland-supervooc): REG_2C 0x7e02 on the first frame of a burst, 0x1a02 on
 * the ones after it.  Those are not the LOW/NORMAL/HIGH bits the vendor
 * source sets, so they may carry the "raise the rail" handshake the adapter
 * is waiting for; mode 0 keeps the source behaviour.
 */
static int opd_vooc_isvbus_mode;
module_param(opd_vooc_isvbus_mode, int, 0644);
MODULE_PARM_DESC(opd_vooc_isvbus_mode,
		 "IS_VUBS_OK reply: 0 = LOW/NORMAL/HIGH bits, 1 = stock capture 0x7e02 then 0x1a02");

static int opd_vooc_allow_extra;
module_param(opd_vooc_allow_extra, int, 0644);
MODULE_PARM_DESC(opd_vooc_allow_extra, "SVOOC reply: extra field bits while allow is on (default 0)");

static int opd_vooc_allow_on_ask;
module_param(opd_vooc_allow_on_ask, int, 0644);
MODULE_PARM_DESC(opd_vooc_allow_on_ask,
		 "1 = allow after model/curve completion even without an observed identity frame");

/*
 * The pump's INTB is GPIO40: the vendor tree has
 *   oplus_spec,irq_gpio = <&pio 40 0>;  interrupts = <9 ...>;
 * on the same node.  It cannot go into our DTB -- UEFI appends ~206 bytes to
 * the tree and its buffer tops out near 65,600 bytes, so the shipped
 * 65,374-byte DTB has only ~20 bytes of real headroom.  Adding the 36 bytes
 * of interrupt-parent/interrupts made the next boot come up with a garbled
 * panel and no shell (2026-12-11).  Resolve the virq from the pinctrl
 * interrupt domain at probe time instead; 0 disables the interrupt path.
 */
static int opd_vooc_irq_gpio = 40;
module_param(opd_vooc_irq_gpio, int, 0644);
MODULE_PARM_DESC(opd_vooc_irq_gpio, "GPIO of the pump INTB line (default 40; 0 = poll only)");

/* Adapter identity we advertise on ASK_FASTCHG_ORNOT:
 *   0 = vendor auto-detect (VOOC3 probe, then lock VOOC20)
 *   1 = SVOOC   (R code 0x06, asks the adapter for SuperVOOC frames)
 *   2 = VOOC30  (R code 0x0C)
 *   3 = VOOC20  (R code 0x04)
 * SVOOC is the profile that lets the adapter raise VBUS to 9-20V for the
 * 67W path.
 */
/* An 80 W SuperVOOC adapter opens with the 0xa8 first frame, which also
 * decodes to a VOOC2 head.  The generic VOOC2 branch answers that probe with
 * the VOOC 3.0 profile, and the adapter settles into VOOC 3.0 (measured
 * 2026-12-13: 5 V / 2.75 A, ASK_FASTCHG repeated forever).  The same adapter
 * switched straight to 0x98/0x8a SVOOC frames when the probe was answered
 * with the SVOOC profile, so ask for SVOOC first; a VOOC-only adapter ignores
 * the profile and stays at 5 V.  Set 0 for devices whose charger is VOOC 2.0.
 */
static int opd_vooc_probe_svooc = 1;
module_param(opd_vooc_probe_svooc, int, 0644);
MODULE_PARM_DESC(opd_vooc_probe_svooc,
		 "answer the 0xa8 first frame with the SVOOC profile (default 1)");

static int opd_vooc_force_type;
module_param(opd_vooc_force_type, int, 0644);
MODULE_PARM_DESC(opd_vooc_force_type,
		 "0 auto, 1 SVOOC, 2 VOOC30, 3 VOOC20");

/* On a normal 10-bit mirror, R field bit 0 (raw TX0 bit 3) becomes
 * AP_ALLOW_FASTCHG (wire TX0 bit 6). Move-head replies shift once more.
 */
static int opd_vooc_allow_bit;
module_param(opd_vooc_allow_bit, int, 0644);
MODULE_PARM_DESC(opd_vooc_allow_bit,
		 "bit position of the allow flag inside the R field (0-4)");

static int opd_vooc_current_expect = SC8547_DEFAULT_CURRENT_EXPECT;
module_param(opd_vooc_current_expect, int, 0644);
MODULE_PARM_DESC(opd_vooc_current_expect,
		 "current_expect code sent in ASK_CURRENT_LEVEL");

/* Report the parallel (dual charge-pump) circuit-R signature, which is what
 * a 67W SuperVOOC adapter looks for.  Only assert this when both pumps are
 * actually available, otherwise the adapter may push more current than one
 * pump can take.
 */
static int opd_vooc_parallel;
module_param(opd_vooc_parallel, int, 0644);
MODULE_PARM_DESC(opd_vooc_parallel,
		 "1 = advertise the parallel (dual CP) SVOOC circuit-R code");

/* Hard override of the circuit-R payload sent in the SVOOC ASK_FASTCHG reply
 * (-1 = auto).  Used to sweep the 5-bit signature space while an adapter keeps
 * re-asking: whichever value makes the adapter advance is the one it expects.
 */
static int opd_vooc_force_r = -1;
module_param(opd_vooc_force_r, int, 0644);
MODULE_PARM_DESC(opd_vooc_force_r, "-1 auto, else raw SVOOC circuit-R value");

/*
 * Permission gate for SuperVOOC boost.  The wire allow bit asks the adapter
 * to raise VBUS and is never sent unless explicitly authorized for a
 * supervised experiment; disabling auto_chg_en alone leaves that request on
 * the wire.
 */
static int opd_vooc_svooc_authorized;
module_param(opd_vooc_svooc_authorized, int, 0644);
MODULE_PARM_DESC(opd_vooc_svooc_authorized,
		 "1 = explicitly authorize SuperVOOC wire allow (default: deny)");

/* Whether the SVOOC ASK_FASTCHG reply asserts the allow bit once the identity
 * round and battery curve are through (the boost grant: measured cp4 boosts
 * within 120 ms of the R|allow answer, cp5 without it never boosts).
 */
static int opd_vooc_svooc_allow = 1;
module_param(opd_vooc_svooc_allow, int, 0644);
MODULE_PARM_DESC(opd_vooc_svooc_allow,
		 "1 = assert allow on ASK_FASTCHG after batt_sys (boost grant)");

/* Per-frame / per-poll protocol tracing.  Off by default: the state machine
 * polls every 3 ms, so one line per RX frame fills the journal faster than
 * anything else the kernel has to say (2026-12-10: ~250k lines in 20 h, half
 * of the 512 MB journal).  Turn it on only while bring-up debugging with
 * `echo 1 > /sys/module/opd_sc8547a/parameters/opd_vooc_trace`.
 */
static bool opd_vooc_trace;
module_param(opd_vooc_trace, bool, 0644);
MODULE_PARM_DESC(opd_vooc_trace, "1 = log every VOOC frame and register exchange");
/* R = 0x06 gives raw 0x31 -> wire 0x30, R | 1 gives 0x39 -> 0x70. */
static bool opd_vooc_tx_convert = true;
module_param(opd_vooc_tx_convert, bool, 0644);
MODULE_PARM_DESC(opd_vooc_tx_convert, "1 = mirror the TX word before REG_2C (vendor), 0 = write it as built");

/* A/B probe for the move-head abort (2026-12-14): every steady-state
 * collapse in the traces follows a move-head GET_BATT_VOL frame, and the
 * reply we send is arithmetically identical to the vendor conversion.
 * 0 = vendor behavior (move conversion), 1 = answer move frames with the
 * normal conversion, 2 = do not answer move frames at all.
 * Measured 2026-12-14 on the SC8547/OPD2407 pair: with mode 1 the adapter
 * continued across move frames (rx=0x41 -> reply -> rx=0x82 52 ms later)
 * and the session stayed up past 78 s at 9.18 V/2.76 A, where vendor
 * conversion died 12-30 s after every grant (0/51 move GET_BATT_VOL frames
 * survived in the 3 h klog).  The adapter evidently reads the reply in the
 * same shifted alignment it sent the frame in, so the extra move reversal
 * double-shifts it.  Mode 1 is therefore the default; 0 remains as a
 * rollback to the vendor arithmetic.
 */
static int opd_vooc_move_mode = 1;
module_param(opd_vooc_move_mode, int, 0644);
MODULE_PARM_DESC(opd_vooc_move_mode,
		 "0 = vendor move conversion, 1 = normal conversion on move frames, 2 = skip move replies");

#define VOOC_TRACE(sc, fmt, ...) \
	do { \
		if (opd_vooc_trace) \
			dev_info(&(sc)->client->dev, fmt, ##__VA_ARGS__); \
	} while (0)

static int opd_sc8547_vooc_shift_from_mask(u8 mask)
{
	return mask ? __builtin_ctz(mask) : 0;
}

static u8 opd_sc8547_vooc_read_mesg(u8 mask, u8 data)
{
	return (data & mask) >> opd_sc8547_vooc_shift_from_mask(mask);
}

static void opd_sc8547_vooc_write_mesg(u8 mask, u8 *pdata, u8 write_data)
{
	u8 shift = opd_sc8547_vooc_shift_from_mask(mask);

	write_data <<= shift;
	*pdata = (*pdata & ~mask) | (write_data & mask);
}

/* Mirror the vendor 10-bit TX bit reversal (convert_tx_bit0_to_bit9). */
static void opd_sc8547_vooc_convert_tx(struct opd_sc8547 *sc)
{
	unsigned int i, src = 0, dst = 0;

	src = ((u16)(sc->vooc_tx_buff[1] & TX1_DET_BIT0_TO_BIT1_MASK) << 8) |
	      sc->vooc_tx_buff[0];
	for (i = 0; i < 10; i++)
		if (src & (1u << i))
			dst |= 1u << (9 - i);
	sc->vooc_tx_buff[1] = (dst >> 8) & TX1_DET_BIT0_TO_BIT1_MASK;
	sc->vooc_tx_buff[0] = dst & 0xFF;
}

static void opd_sc8547_vooc_convert_tx_move(struct opd_sc8547 *sc);

/* REG_2E/2F is read-to-clear. TX status can arrive without an RX frame.
 * Count only actual hardware reads, including those in the retry loop.
 */
static int opd_sc8547_vooc_read_status(struct opd_sc8547 *sc, u8 buf[2])
{
	int ret;

	lockdep_assert_held(&sc->vooc_lock);
	ret = opd_sc8547_read_block(sc, SC8547_REG_2E, buf, 2);
	if (ret < 0)
		return ret;
	if (buf[1] & TXDATA_WR_FAIL_FLAG_MASK)
		sc->vooc_tx_fail_count++;
	if (buf[1] & TXDATA_DONE_FLAG_MASK) {
		if (!sc->vooc_tx_done_count)
			dev_info(&sc->client->dev,
				 "vooc: first TXDATA_DONE (flag=0x%02x)\n", buf[1]);
		sc->vooc_tx_done_count++;
	}
	return 0;
}

static int opd_sc8547_vooc_send_tx(struct opd_sc8547 *sc, u8 phase_cmd,
				   u8 *wire_tx0)
{
	u16 val;
	u8 raw0 = sc->vooc_tx_buff[0], raw1 = sc->vooc_tx_buff[1];
	unsigned int i;
	u8 retry_status = 0xff;
	int ret;

	sc->vooc_send_ts = ktime_get();
	if (sc->vooc_move_head && opd_vooc_move_mode == 2) {
		dev_info(&sc->client->dev,
			 "vooc: move_mode=2, skipping reply to move frame cmd=0x%02x raw=%02x/%02x\n",
			 phase_cmd, raw0, raw1);
		sc->vooc_move_head = false;
		if (wire_tx0)
			*wire_tx0 = raw0;
		return 0;
	}
	if (opd_vooc_tx_convert) {
		if (sc->vooc_move_head && opd_vooc_move_mode != 1)
			opd_sc8547_vooc_convert_tx_move(sc);
		else
			opd_sc8547_vooc_convert_tx(sc);
	}
	if (wire_tx0)
		*wire_tx0 = sc->vooc_tx_buff[0];
	sc->vooc_move_head = false;
	val = ((u16)sc->vooc_tx_buff[0] << 8) | sc->vooc_tx_buff[1];
	ret = opd_sc8547_write_word(sc, SC8547_REG_2C, val);

	VOOC_TRACE(sc, "vooc: reply tx raw=%02x/%02x wire=%02x/%02x REG_2C=0x%04x cmd=0x%02x\n",
		 raw0, raw1, sc->vooc_tx_buff[0], sc->vooc_tx_buff[1], val,
		 sc->vooc_adapter_mesg);

	/* Optional retries stop at the first completion or new RX frame. */
	for (i = 0; ret >= 0 && i < max(opd_vooc_tx_retry, 0); i++) {
		u8 buf[2];

		udelay(opd_vooc_tx_retry_us);
		ret = opd_sc8547_vooc_read_status(sc, buf);
		if (ret < 0)
			break;
		retry_status = buf[1];
		if (buf[1] & RXDATA_DONE_FLAG_MASK) {
			/* Never overwrite a new reply slot with the previous word. */
			memcpy(sc->vooc_pending_rx, buf, sizeof(buf));
			break;
		}
		if (buf[1] & TXDATA_DONE_FLAG_MASK)
			break;
		ret = opd_sc8547_write_word(sc, SC8547_REG_2C, val);
	}
	if (opd_vooc_frame_log)
		dev_info(&sc->client->dev,
			 "vooc: tx REG_2C=0x%04x retries=%u/%d status=0x%02x fail=%u done=%u us=%llu\n",
			 val, i, opd_vooc_tx_retry, retry_status,
			 sc->vooc_tx_fail_count, sc->vooc_tx_done_count,
			 (unsigned long long)ktime_us_delta(ktime_get(), sc->vooc_send_ts));

	if (ret < 0)
		return ret;
	/* GET_BATT_VOL also latches the same word for the next slot. */
	if (phase_cmd == VOOC_CMD_GET_BATT_VOL)
		return opd_sc8547_write_word(sc, SC8547_REG_31, val);
	return 0;
}

/* Vendor vbus/vbatt sanity check (oplus_voocphy_vbus_vbatt_detect):
 * diff = cp_vbus - cp_vbat (x2 for SVOOC); <100mV LOW, >200mV HIGH,
 * otherwise NORMAL.  A NORMAL verdict with vbus/vbatt below 2V is forced
 * to HIGH for the first 3 occurrences (sensor warm-up), then accepted.
 */
/* Ceiling for the requested current, from the SOC curve. */
static u8 opd_sc8547_vooc_cur_ceiling(struct opd_sc8547 *sc)
{
	/*
	 * Requested charge current (100 mA units) as a function of state of
	 * charge.  Mirrors the shape of the vendor batt_sys curve: full rate in
	 * the middle of the range, very little near the top.  A high SOC with a
	 * full-rate request is one of the things such an adapter refuses.
	 */
	int soc = sc->vooc_soc > 0 ? sc->vooc_soc : opd_vooc_batt_soc;

	if (opd_vooc_force_cur_expect >= 0)
		return (u8)clamp_val(opd_vooc_force_cur_expect, 0, 0x7f);
	if (soc >= 95)
		return 10;   /* 1.0 A */
	if (soc >= 90)
		return 15;   /* 1.5 A */
	if (soc >= 85)
		return 20;   /* 2.0 A */
	if (soc >= 75)
		return 30;   /* 3.0 A */
	return (u8)clamp_val(opd_vooc_current_expect, 0, 0x7f);
}

/*
 * The adapter steers VBUS to whatever input current we ask for, and the 2:1
 * pump only converts while VBUS stays inside roughly [2*vbatt, 9.0V]: above
 * ~9.3V its 2x output hits VBAT_OVP (4.65V) and the chip clears CHG_EN by
 * itself.  Asking for the full current straight away makes the adapter sprint
 * from 4.4V to 10.8V in ~200ms, straight past the pump's window, so this
 * mirrors the vendor adjust_curr machinery: start low, raise the request in
 * steps while the loop actually delivers, back off the moment VBUS runs away.
 */
#define VOOC_CUR_START			20	/* 2.0 A: 0.5 A never left the 8 V step */
#define VOOC_CUR_MIN			3	/* 0.3 A */
#define VOOC_CUR_STEP_MS		200
#define VOOC_CUR_VBUS_HOLD_MV		8900
#define VOOC_CUR_VBUS_PANIC_MV		9200

static void opd_sc8547_vooc_cur_tick(struct opd_sc8547 *sc)
{
	u8 ceiling = opd_sc8547_vooc_cur_ceiling(sc);
	/*
	 * The adapter holds the rail at roughly twice VBAT, so a fixed 9.2 V
	 * ceiling called a healthy 9.44 V session (VBAT 4.48 V, ratio 2.1) an
	 * overvoltage and backed the request down to 0.3 A while the pump was
	 * still drawing 3.2 A.  Compare against the 2:1 target instead; the
	 * fixed limits stay as a floor for a cold or absent battery reading.
	 */
	u16 panic_mv = max_t(u16, 2 * (u16)sc->cp_vbat + 900,
			     (u16)VOOC_CUR_VBUS_PANIC_MV);
	u16 hold_mv = max_t(u16, 2 * (u16)sc->cp_vbat + 300,
			    (u16)VOOC_CUR_VBUS_HOLD_MV);

	if (sc->cp_vbus < 6000) {
		/* back in the 5 V world: the next boost starts from scratch */
		sc->cur_loop_active = false;
		sc->cur_req = 0;	/* re-advertise the ceiling on the next ask */
		sc->cur_vbus_max = 0;
		return;
	}

	/* Staged high-SOC exit: hold the minimum request and let the adapter pull
	 * the rail down.  Climbing here would keep it pinned at 2*VBAT and make
	 * the handover violent.
	 */
	if (sc->vooc_retiring || sc->vooc_retired) {
		sc->cur_req = VOOC_CUR_MIN;
		return;
	}

	if (!sc->cur_loop_active) {
		sc->cur_loop_active = true;
		sc->cur_req = min_t(u8, VOOC_CUR_START, ceiling);
		sc->cur_steps = 0;
		sc->cur_vbus_max = sc->cp_vbus;
		sc->cur_ts = jiffies;
		VOOC_TRACE(sc,
			 "vooc: cur loop start vbus=%dmV req=%u ceiling=%u\n",
			 sc->cp_vbus, sc->cur_req, ceiling);
		return;
	}

	if (sc->cp_vbus > sc->cur_vbus_max)
		sc->cur_vbus_max = sc->cp_vbus;

	/* panicked past the pump window: drop hard and restart the climb */
	if (sc->cp_vbus > panic_mv) {
		u8 old = sc->cur_req;

		sc->cur_req = max_t(u8, VOOC_CUR_MIN,
				    sc->cur_req > 2 ? sc->cur_req - 2 : VOOC_CUR_MIN);
		sc->cur_vbus_max = sc->cp_vbus;
		sc->cur_ts = jiffies;
		VOOC_TRACE(sc,
			 "vooc: cur loop backoff vbus=%dmV req %u->%u ichg=%dmA\n",
			 sc->cp_vbus, old, sc->cur_req, sc->cp_ichg);
		return;
	}

	if (!time_after(jiffies, sc->cur_ts + msecs_to_jiffies(VOOC_CUR_STEP_MS)))
		return;

	sc->cur_ts = jiffies;
	sc->cur_vbus_max = sc->cp_vbus;
	if (sc->cur_req >= ceiling)
		return;
	/* only climb when the pump is actually following the request */
	if (sc->cp_vbus < hold_mv &&
	    sc->cp_ichg >= (int)sc->cur_req * 100 * 6 / 10) {
		sc->cur_req++;
		sc->cur_steps++;
		/*
		 * One shot: the adapter answers the magic with a single
		 * ASK_CURRENT_LEVEL.  Repeating it every frame (the vendor
		 * allows 5 tries) makes the adapter abort the whole session
		 * when the current still does not follow.
		 */
		sc->vooc_need_change_current = 1;
		VOOC_TRACE(sc,
			 "vooc: cur loop up req=%u vbus=%dmV ichg=%dmA steps=%u\n",
			 sc->cur_req, sc->cp_vbus, sc->cp_ichg, sc->cur_steps);
	}
}

/* Current handed to the adapter: the ramped request, not the raw ceiling. */
static u8 opd_sc8547_vooc_cur_expect(struct opd_sc8547 *sc)
{
	u8 ceiling = opd_sc8547_vooc_cur_ceiling(sc);

	/*
	 * Before the current loop starts, advertise the full ceiling.  The stock
	 * trace answers the first ASK_CURRENT with 0x1f (3.1 A); an adapter asked
	 * for 0.5 A has no reason to leave 5 V at all, because 0.5 A at 5 V is
	 * something it can already deliver.  Once the rail is boosted the loop
	 * takes over and ramps from VOOC_CUR_START as before.
	 */
	return sc->cur_req ? min_t(u8, sc->cur_req, ceiling) : ceiling;
}

static u8 opd_sc8547_vooc_vbus_status(struct opd_sc8547 *sc)
{
	s32 diff;
	s32 vbat_ref = (s32)sc->cp_vbat;
	bool x2 = sc->vooc_adapter_type == ADAPTER_TYPE_SVOOC;

	/*
	 * Vendor detect (oplus_voocphy_vbus_vbatt_detect(),
	 * oplus_ap_voocphy.c:2470-2484) compares the rail against the *gauge*
	 * battery voltage, unsteered: LOW below 2*gauge+100 mV, HIGH above
	 * 2*gauge+200 mV.  The adapter regulates to 2*reported+~100 mV where
	 * reported is the rail-derived estimate (GET_BATT_VOL), so at vendor
	 * equilibrium diff sits in [100,200] and NORMAL is reached naturally.
	 *
	 * Comparing against the steered reference (+120 mV) instead shifted
	 * diff by -240 mV: the rail sat in the LOW branch at a healthy
	 * equilibrium, the peak-hold anti-windup below then fabricated NORMAL,
	 * and the adapter stepped the rail *down* towards 2*reported+100 with
	 * the new estimate, collapsing ichg to ~0.5 A at ~zero headroom and
	 * finally to the 18 mA parked rail (measured 2026-12-14: NORMAL at
	 * 8707 mV -> 8385 mV/530 mA within a second).  Use the raw cp_vbat;
	 * only the explicit VBUS-target mode compares against its setpoint.
	 */
	if (x2 && opd_vooc_vbus_target_mv > 0)
		vbat_ref = opd_vooc_steer_vbat(sc);

	if (x2)
		diff = (s32)sc->cp_vbus - vbat_ref * 2;
	else
		diff = (s32)sc->cp_vbus - vbat_ref;

	/*
	 * Vendor diff-only logic (oplus_ap_voocphy.c:2470-2484): no pre-boost
	 * special case.  Answering LOW at 5 V is exactly what makes a
	 * VOOC3/SVOOC adapter take its first step to 8 V; the earlier override
	 * that answered NORMAL below the 2x target is what pinned VBUS at
	 * 5.0 V for a whole session.
	 */

	if (x2 && sc->chg_en && sc->cp_vbus >= VOOC_CUR_VBUS_PANIC_MV) {
		sc->vooc_vbatt_err_count = 0;
		return VOOC_VBUS_HIGH;
	}
	/*
	 * An enabled pump that draws no input current is not charging, whatever
	 * the rail says: measured 2026-12-13 the adapter parked at 8.33 V with a
	 * 4.24 V battery (2xVBAT = 8.47 V), IBUS 20 mA and an external meter
	 * reading 0 A.  The diff-only verdict called that NORMAL, so nothing
	 * ever asked for more voltage and the session sat there until a manual
	 * restart.  No current means the rail has to go up.
	 */
	if (x2 && sc->chg_en && sc->cp_ichg < VOOC_CHG_MIN_MA) {
		sc->vooc_vbatt_err_count = 0;
		return VOOC_VBUS_LOW;
	}
	/*
	 * For the pump the headroom is what sets the charge current: VOUT is
	 * VBUS/2, so a rail sitting a few tens of millivolts above 2*VBAT pushes
	 * almost nothing (measured 2026-12-13: 8.63 V against 4.30 V, 0.5 A).
	 * Demand at least 60 mV of headroom, and only back off above 600 mV,
	 * which is the span between the adapter's coarse 300 mV steps: a 200 mV
	 * upper edge made 9.0 V (+400 mV) read HIGH, the adapter stepped down to
	 * 8.6 V (+20 mV) and the session parked at 0.5 A.
	 */
	if (x2) {
		if (diff < opd_vooc_vbus_low_deadband) {
			sc->vooc_vbatt_err_count = 0;
			/*
			 * Anti-windup.  With the unsteered reference this only fires
			 * when the adapter is at its own ceiling (diff pinned <100 mV
			 * and the rail no longer rising): keep answering LOW there
			 * and the adapter eventually gives up and dives to 5 V
			 * (measured 2026-12-13 under the old steered reference, where
			 * it also fired at healthy equilibrium -- see above).  At a
			 * genuine ceiling a NORMAL merely confirms the rail the
			 * adapter is already holding at its maximum.  The no-current
			 * case above is handled before this and keeps asking.
			 */
			if (sc->chg_en && sc->cp_ichg >= VOOC_CHG_MIN_MA) {
				if ((s32)sc->cp_vbus > (s32)sc->vooc_vbus_peak + 40) {
					sc->vooc_vbus_peak = sc->cp_vbus;
					sc->vooc_vbus_peak_ts = jiffies;
				} else if (sc->vooc_vbus_peak_ts &&
					   time_after(jiffies, sc->vooc_vbus_peak_ts +
						      msecs_to_jiffies(VOOC_VBUS_PEAK_HOLD_MS))) {
					sc->vooc_vbus_peak_ts = jiffies;
					dev_info_ratelimited(&sc->client->dev,
						"vooc: VBUS stopped rising (%dmV, vbatt %dmV), answering NORMAL\n",
						sc->cp_vbus, sc->cp_vbat);
					return VOOC_VBUS_NORMAL;
				}
			}
			return VOOC_VBUS_LOW;
		}
		if (diff > opd_vooc_vbus_high_margin) {
			sc->vooc_vbatt_err_count = 0;
			return VOOC_VBUS_HIGH;
		}
	} else if (diff < -opd_vooc_vbus_low_deadband) {
		sc->vooc_vbatt_err_count = 0;
		return VOOC_VBUS_LOW;
	} else if (diff > opd_vooc_vbus_high_margin) {
		sc->vooc_vbatt_err_count = 0;
		return VOOC_VBUS_HIGH;
	}
	if (sc->cp_vbus < NORMAL_VBUS_MIN || sc->cp_vbat < NORMAL_VBAT_MIN) {
		if (sc->vooc_vbatt_err_count < VBUS_VBATT_ERR_NUM) {
			sc->vooc_vbatt_err_count++;
			return VOOC_VBUS_HIGH;
		}
		sc->vooc_vbatt_err_count = 0;
		dev_err(&sc->client->dev,
			"vooc: vbus/vbatt sanity err (vbus=%d vbat=%d)\n",
			sc->cp_vbus, sc->cp_vbat);
	} else {
		sc->vooc_vbatt_err_count = 0;
	}
	return VOOC_VBUS_NORMAL;
}

/* Vendor move-head TX conversion: same 10-bit inversion, then >>1.
 * Used when the adapter frame carried a move head (e.g. rx=0x54).
 */
static void opd_sc8547_vooc_convert_tx_move(struct opd_sc8547 *sc)
{
	unsigned int i, src = 0, dst = 0;

	src = ((u16)(sc->vooc_tx_buff[1] & TX1_DET_BIT0_TO_BIT1_MASK) << 8) |
	      sc->vooc_tx_buff[0];
	for (i = 0; i < 10; i++)
		if (src & (1u << i))
			dst |= 1u << (9 - i);
	dst >>= 1;
	sc->vooc_tx_buff[1] = (dst >> 8) & TX1_DET_BIT0_TO_BIT1_MASK;
	sc->vooc_tx_buff[0] = dst & 0xFF;
}

/* Invalidate software state even when I/O fails. Hardware ownership is
 * released separately, only after disabling the pump succeeds.
 */
static void opd_sc8547_vooc_clear_session(struct opd_sc8547 *sc)
{
	sc->vooc_negotiating = false;
	sc->vooc_grant_type = ADAPTER_TYPE_NONE;
	sc->vooc_wait_probe = false;
	sc->vooc_pending_rx[1] = 0;
	sc->adapter_info = 0;
	sc->cp_vbus = 0;
	sc->cp_vbat = 0;
	sc->cp_vsys = 0;
	sc->cp_ichg = 0;
	sc->cp_status = 0;
	sc->vooc_telemetry_ts = 0;
	/* Never zero a jiffies deadline: a session cleared long after boot would
	 * then look overdue on the very next poll and restart in a tight loop.
	 * Zero only surfaces within 5 s of boot, which is why the replay harness
	 * (jiffies near ULONG_MAX) never caught it; the device hit 40 restarts
	 * in 140 ms right after a module reload at 644 s uptime.
	 */
	sc->vooc_switch_ts = jiffies;
	sc->vooc_idle_ts = 0;
	sc->vooc_last_rx = 0;
	sc->vooc_tx_buff[0] = 0;
	sc->vooc_tx_buff[1] = 0;
	sc->vooc_head_err_count = 0;
	sc->vooc_vbatt_err_count = 0;
	sc->vooc_start_valid_frame = false;
	sc->vooc_ignore_count = 0;
	sc->vooc_need_change_current = 0;
	sc->vooc_current_expect = clamp_val(opd_vooc_current_expect, 0, 0x7f);
	sc->cur_loop_active = false;
	sc->cur_req = 0;
	sc->cur_ts = 0;
	sc->cur_vbus_max = 0;
	sc->cur_steps = 0;
	sc->chg_arm_pending = false;
	sc->vooc_parked = false;
	sc->vooc_park_ts = jiffies;
	sc->vooc_vbus_gap_ts = 0;
	sc->vooc_retiring = false;
	/* vooc_retired and vooc_denied deliberately survive this and every later
	 * clear: they keep the boost off for the rest of the current attach (the
	 * high-SOC exit / a policy refusal).  Only a real replug or an explicit
	 * debugfs start drops them.
	 */
	sc->vooc_retire_ts = jiffies;
	sc->vooc_vbus_peak = 0;
	sc->vooc_vbus_peak_ts = 0;
	sc->chg_fail_count = 0;
	sc->chg_en_ts = 0;
	sc->chg_arm_ts = 0;
	sc->cp_seq_done = false;
	sc->wd_ts = jiffies;
	sc->vooc_health_ts = jiffies;
	sc->stat_ts = 0;
	sc->vooc_frame_ts = 0;
	sc->vooc_send_ts = 0;
	sc->vooc_last_frame_ts = jiffies;
	sc->vooc_irq_ts = 0;
	sc->vooc_adapter_type = ADAPTER_TYPE_NONE;
	sc->vooc_head = 0;
	sc->vooc_move_head = false;
	sc->vooc_adapter_mesg = VOOC_CMD_UNKNOWN;
	sc->vooc_next_cmd = VOOC_CMD_ASK_FASTCHG_ORNOT;
	sc->vooc_ask_cmd = VOOC_CMD_UNKNOWN;
	sc->vooc_fastchg_allow = false;
	sc->vooc_batt_sys_finished = false;
	sc->vooc_rand_start = false;
	sc->vooc_ident_seen = false;
	sc->vooc_ask_vol_again = false;
	sc->vooc_model_count = 0;
	sc->vooc_model_ver = 0;
	sc->vooc_batt_sys = 0;
	sc->vooc_detect_count = 0;
	sc->vooc_ask_vooc3_detect = false;
	sc->vooc_vooc30_frames = 0;
	sc->vooc_check_count = 0;
	sc->vooc_check_n = 0;
	sc->vooc_check_ok = false;
	sc->vooc_code_local = 0;
	sc->vooc_code_echo = 0;
	sc->vooc_code_far = 0;
	sc->vooc_ask_check_count = ADAPTER_ASK_CHECK_COUNT;
	sc->vooc_vbus_status = VOOC_VBUS_NORMAL;
	sc->vooc_isvbus_n = 0;
	sc->vooc_progress_ts = jiffies;
}

static int opd_sc8547_vooc_set_main_suspend(struct opd_sc8547 *sc,
					    bool suspend)
{
	int ret;

	if (sc->vooc_main_suspended == suspend)
		return 0;

	ret = opd_mt6375_set_fastchg_suspended(suspend);
	if (!ret)
		sc->vooc_main_suspended = suspend;
	return ret;
}

static int opd_sc8547_vooc_disable_pump(struct opd_sc8547 *sc)
{
	u8 reg07;
	int ret;

	ret = opd_sc8547_set_chg_enable(sc, false);
	if (ret)
		return ret;
	/* A successful write is not enough: confirm the enable latch actually
	 * cleared before handing the battery back to the main charger.  If the
	 * readback fails or CHG_EN is still set, both paths could conduct, so
	 * the main charger stays suspended and the caller retries.
	 */
	ret = opd_sc8547_read_byte(sc, SC8547_REG_07, &reg07);
	if (ret)
		return ret;
	if (reg07 & SC8547_CHG_EN)
		return -EIO;
	sc->chg_en = false;
	return opd_sc8547_vooc_set_main_suspend(sc, false);
}

/* A partial model/curve cannot be resumed. Only accept a new probe after
 * the pulse, even if the old exchange ends in bytes with a valid head.
 */
static int opd_sc8547_vooc_reset_state(struct opd_sc8547 *sc)
{
	int ret;

	opd_sc8547_vooc_clear_session(sc);
	ret = opd_sc8547_vooc_disable_pump(sc);
	if (!ret)
		ret = opd_sc8547_send_handshake(sc);
	if (ret) {
		dev_err_ratelimited(&sc->client->dev,
				    "vooc: session reset failed: %d\n", ret);
		sc->vooc_restart_pending = true;
		mod_delayed_work(system_percpu_wq, &sc->vooc_work,
				 msecs_to_jiffies(100));
		return ret;
	}
	sc->hs_state = HS_WAIT;
	sc->vooc_wait_probe = true;
	sc->vooc_negotiating = true;
	return 0;
}

/* Vendor oplus_voocphy_calcucate_identification_code: derive the 9-bit local
 * code from the nonce and scatter both the present and the next round into
 * the TX data bits.
 */
static void opd_sc8547_vooc_calc_identification_code(struct opd_sc8547 *sc)
{
	u8 *tx0 = &sc->vooc_tx_buff[0];
	u8 *tx1 = &sc->vooc_tx_buff[1];
	u8 l = sc->vooc_rand_l, h = sc->vooc_rand_h;
	u8 id_l, id_h, echo_l, echo_h;

	sc->vooc_code_local = ((u16)h << 9) | ((u16)l << 1);

	/*
	 * Five tx0 bits of the identification reply itself: stock at 0x166960
	 * does `bfi w13, w9, #3, #5` with w9 built at 0x1668f4-0x166938 from the
	 * two 7-bit nonce halves.  Bit by bit: b0 = l6, b1 = l4, b2 = h6,
	 * b3 = l0, b4 = h0.  tx1 gets two bits ((l>>1)&2) | ((h>>4)&1) at
	 * 0x16693c.
	 */
	id_l = (((l >> 6) & 1) << 0) | (((l >> 4) & 1) << 1) |
	       (((h >> 6) & 1) << 2) | (((l >> 0) & 1) << 3) |
	       (((h >> 0) & 1) << 4);
	id_h = (((l >> 1) & 2)) | ((h >> 4) & 1);

	/*
	 * The six echo frames that follow carry a DIFFERENT 5+2 bits
	 * (stock builds [0x100]/[0x101] at 0x166944/0x166964 and inserts them
	 * at case 5, 0x1670c8): b0 = l3, b1 = h5, b2 = l5, b3 = h1, b4 = h2;
	 * tx1 b0 = l1, b1 = h3.  Using id_l/id_h here instead is what made the
	 * adapter's echo disagree with the local code.
	 */
	echo_l = (((l >> 3) & 1) << 0) | (((h >> 5) & 1) << 1) |
		 (((l >> 5) & 1) << 2) | (((h >> 1) & 3) << 3);
	echo_h = (((h >> 2) & 2)) | ((l >> 1) & 1);

	sc->vooc_code_idl = id_l;
	sc->vooc_code_present_l = echo_l;
	sc->vooc_code_present_h = echo_h;

	/*
	 * Stock also builds a packed byte at 0x1668ec-0x166964 and stores it in
	 * [0x7f]; its bits are, in order: b0 = h4, b1 = l2, b2 = old[0x7f].b2
	 * (kept across rounds), b3 = l6, b4 = l4, b5 = h6, b6 = l0, b7 = h0.
	 * Kept for the trace so the next session can be solved by hand against
	 * the adapter's six echoed nibbles.
	 */
	sc->vooc_code_echo = (u16)((((h >> 4) & 1) << 0) | (((l >> 2) & 1) << 1) |
				   (((l >> 6) & 1) << 3) | (((l >> 4) & 1) << 4) |
				   (((h >> 6) & 1) << 5) | (((l >> 0) & 1) << 6) |
				   (((h >> 0) & 1) << 7));

	opd_sc8547_vooc_write_mesg(TX0_DET_BIT3_TO_BIT7_MASK, tx0, id_l);
	opd_sc8547_vooc_write_mesg(TX1_DET_BIT0_TO_BIT1_MASK, tx1, id_h);

	VOOC_TRACE(sc,
		 "vooc: id code local=0x%03x rand l=0x%02x h=0x%02x id=0x%02x/0x%02x echo=0x%02x/0x%02x\n",
		sc->vooc_code_local, l, h, id_l, id_h, echo_l, echo_h);
}

/* The tested adapter advances directly to model/curve requests. */
static void opd_sc8547_vooc_handle_identification(struct opd_sc8547 *sc)
{
	u16 rnd = 0;

	if (sc->vooc_ask_check_count == 0 || !sc->vooc_rand_start) {
		dev_info(&sc->client->dev,
			 "vooc: identification ignored (count=%u rand_start=%d)\n",
			sc->vooc_ask_check_count, sc->vooc_rand_start);
		return;
	}

	/* Keep the measured no-echo path. Consuming the next commands as
	 * nonce nibbles loses the model. Identification alone grants nothing.
	 */
	return;

	sc->vooc_ask_check_count--;
	get_random_bytes(&rnd, sizeof(rnd));
	sc->vooc_rand_l = (u8)rnd & 0x7F;
	sc->vooc_rand_h = (u8)(rnd >> 8) & 0x7F;

	/* Reference path for adapters with the six-frame echo exchange. */
	sc->vooc_ask_cmd = VOOC_CMD_ADAPTER_CHECK_COMMU_PROCESS;
	sc->vooc_check_count = ADAPTER_CHECK_COMMU_TIMES;
	opd_sc8547_vooc_calc_identification_code(sc);
}

/* Vendor oplus_voocphy_handle_adapter_check_commu_process_cmd: the adapter
 * echoes the code back four bits per frame; rebuild it and compare.
 */
static void opd_sc8547_vooc_handle_check_commu(struct opd_sc8547 *sc)
{
	u8 *tx0 = &sc->vooc_tx_buff[0];
	u8 *tx1 = &sc->vooc_tx_buff[1];

	/*
	 * Stock reads the echoed nibble as the LOW half of the raw frame byte:
	 * [0x1d6]/[0x1e6] select `(raw >> (1 - half)) & 0xf`, and the whole
	 * exchange runs with half = 1, i.e. mesg = raw & 0xf (0x166150).
	 * Taking the command field (bits 1..4) instead shifts every chunk by
	 * one bit, which is why the assembled code never matched.
	 */
	u8 mesg = sc->vooc_adapter_mesg;

	if (sc->vooc_check_count >= 1 && sc->vooc_check_count <= 5)
		sc->vooc_check_raw[5 - sc->vooc_check_count] = sc->vooc_last_rx;

	VOOC_TRACE(sc, "vooc: check_commu cnt=%u mesg=0x%02x far=0x%03x\n",
		 sc->vooc_check_count, mesg, sc->vooc_code_far);

	/*
	 * Stock answers every confirmation frame with the same byte, `[0x12f] & 7`
	 * written straight into the TX buffer (0x166198-0x1661a4).  [0x12f] is set
	 * to 6 once (0x166e18) and never decremented during the exchange, so the
	 * reply is a constant 0x06 -- the countdown lives in [0x81] (retries), not
	 * in the answer.  An empty reply (head only) is what made every round get
	 * torn down and restarted.
	 * `mesg == 4` is the adapter telling us the round is complete
	 * (0x16616c-0x166178 clears the wait flag); the assembled code is only
	 * logged, not used as an accept criterion.
	 */
	/*
	 * mesg == 4 only clears the adapter's wait flag upstream (0x16616c); it is
	 * not an accept verdict.  Success is far == local, nothing else.
	 */

	switch (sc->vooc_check_count) {
	case 5:
		/*
		 * Vendor 0x220D: the confirmation phase starts by sending the
		 * OTHER seven bits of the local code ([0x100]/[0x101]), i.e.
		 * the ones the identification reply did not carry.  Together
		 * the two frames hand the adapter all 14 bits; it echoes them
		 * back four bits per frame and we compare with our own copy.
		 * Sending a constant 0x06 here left the adapter nothing to
		 * echo, which is why far stayed 0x8000 forever.
		 */
		opd_sc8547_vooc_write_mesg(TX0_DET_BIT3_TO_BIT7_MASK, tx0,
					   sc->vooc_code_present_l);
		opd_sc8547_vooc_write_mesg(TX1_DET_BIT0_TO_BIT1_MASK, tx1,
					   sc->vooc_code_present_h);
		break;
	case 4:
		/* First echoed nibble replaces far; vendor 0x2213. */
		sc->vooc_code_far = (u16)mesg << 12;
		opd_sc8547_vooc_write_mesg(TX0_DET_BIT5_MASK, tx0, BIT_ACTIVE);
		break;
	case 3:
		sc->vooc_code_far |= (u16)mesg << 8;
		opd_sc8547_vooc_write_mesg(TX0_DET_BIT5_MASK, tx0, BIT_ACTIVE);
		break;
	case 2:
		sc->vooc_code_far |= (u16)mesg << 4;
		opd_sc8547_vooc_write_mesg(TX0_DET_BIT5_MASK, tx0, BIT_ACTIVE);
		break;
	case 1:
		sc->vooc_code_far |= (u16)mesg;
		sc->vooc_code_far &= 0xfefe;
		opd_sc8547_vooc_write_mesg(TX0_DET_BIT5_MASK, tx0, BIT_ACTIVE);
		if (sc->vooc_code_far == sc->vooc_code_local)
			sc->vooc_check_ok = true;
		dev_info(&sc->client->dev,
			 "vooc: round l=0x%02x h=0x%02x local=0x%04x far=0x%04x ok=%d raw=%02x,%02x,%02x,%02x,%02x\n",
			 sc->vooc_rand_l, sc->vooc_rand_h, sc->vooc_code_local,
			 sc->vooc_code_far, sc->vooc_check_ok,
			 sc->vooc_check_raw[0], sc->vooc_check_raw[1],
			 sc->vooc_check_raw[2], sc->vooc_check_raw[3],
			 sc->vooc_check_raw[4]);
		sc->vooc_ask_cmd = VOOC_CMD_UNKNOWN;
		break;
	default:
		break;
	}
}

/* Vendor handler set for SVOOC/VOOC30: model nibble exchange, battery-sys
 * curve replay, then identification.  svooc_batt_sys_curve[][] comes from the
 * stock DT (oplus_spec,svooc_batt_sys_curve, 6 rows x 7 bits).
 */
static const u8 opd_svooc_batt_sys_curve[BATT_SYS_ARRAY][2] = {
	{ 0x0a, 0x00 },
	{ 0x0f, 0x00 },
	{ 0x0c, 0x01 },
	{ 0x0f, 0x00 },
	{ 0x08, 0x03 },
	{ 0x0f, 0x00 },
};

/* Vendor oplus_voocphy_handle_tell_model_cmd. */
static void opd_sc8547_vooc_handle_tell_model(struct opd_sc8547 *sc)
{
	sc->vooc_model_ver = 0;
	sc->vooc_batt_sys_finished = false;
	sc->vooc_fastchg_allow = false;
	sc->vooc_model_count = ADAPTER_MODEL_TIMES;
	sc->vooc_ask_cmd = VOOC_CMD_TELL_MODEL_PROCESS;
	opd_sc8547_vooc_write_mesg(TX0_DET_BIT4_MASK, &sc->vooc_tx_buff[0],
				   BIT_ACTIVE);
	opd_sc8547_vooc_write_mesg(TX0_DET_BIT6_MASK, &sc->vooc_tx_buff[0],
				   BIT_ACTIVE);
	VOOC_TRACE(sc, "vooc: tell_model\n");
}

/* Vendor oplus_voocphy_handle_tell_model_process_cmd: two data frames carry
 * the adapter model version, high nibble first.
 */
static void opd_sc8547_vooc_handle_tell_model_process(struct opd_sc8547 *sc)
{
	u8 *tx0 = &sc->vooc_tx_buff[0];

	if (sc->vooc_model_count == 2) {
		sc->vooc_model_ver = sc->vooc_adapter_mesg << 4;
		opd_sc8547_vooc_write_mesg(TX0_DET_BIT5_MASK, tx0, BIT_ACTIVE);
	} else if (sc->vooc_model_count == 1) {
		opd_sc8547_vooc_write_mesg(TX0_DET_BIT5_MASK, tx0, BIT_ACTIVE);
		sc->vooc_model_ver |= sc->vooc_adapter_mesg;
		sc->vooc_model_ver &= 0x7F;
		dev_info(&sc->client->dev, "vooc: adapter model 0x%02x\n",
			 sc->vooc_model_ver);
		sc->vooc_ask_cmd = VOOC_CMD_UNKNOWN;
	}
}

/* Vendor oplus_voocphy_handle_ask_bat_model_cmd. */
static void opd_sc8547_vooc_handle_ask_bat_model(struct opd_sc8547 *sc)
{
	sc->vooc_batt_sys_finished = false;
	sc->vooc_fastchg_allow = false;
	sc->vooc_batt_sys = BATT_SYS_ARRAY + 1;
	sc->vooc_ask_cmd = VOOC_CMD_ASK_BATT_SYS_PROCESS;
	opd_sc8547_vooc_write_mesg(TX0_DET_BIT3_TO_BIT6_MASK,
				   &sc->vooc_tx_buff[0], BATT_SYS_VOL_CUR_PAIR);
	VOOC_TRACE(sc, "vooc: ask_bat_model\n");
}

/* Vendor oplus_voocphy_handle_ask_bat_model_process_cmd: replay the curve
 * rows bottom-up, one row per adapter frame.
 */
static int opd_sc8547_vooc_handle_batt_sys_process(struct opd_sc8547 *sc)
{
	u8 idx;

	if (!sc->vooc_batt_sys || sc->vooc_batt_sys > BATT_SYS_ARRAY)
		return -EPROTO;
	/*
	 * The vendor's copycat rejection (oplus_ap_voocphy.c:2360-2370) is
	 * armed only when the identification round passed and
	 * irq_tx_fail_num is zero.  This adapter interleaves ASK_FASTCHG /
	 * IDENTIFICATION frames between the curve rows, so the received
	 * command nibble is not the row index; matching it unconditionally
	 * reset the session on the first 0x88 (phase=0xf3 failed -71) and
	 * re-handshook every 5 s on the device.  With its copycat gate closed
	 * the vendor replays the next row for every frame, which is what the
	 * OPD2407 traces show.
	 */
	idx = sc->vooc_batt_sys - 1;
	opd_sc8547_vooc_write_mesg(TX0_DET_BIT3_TO_BIT7_MASK,
				   &sc->vooc_tx_buff[0],
				   opd_svooc_batt_sys_curve[idx][0]);
	opd_sc8547_vooc_write_mesg(TX1_DET_BIT0_TO_BIT1_MASK,
				   &sc->vooc_tx_buff[1],
				   opd_svooc_batt_sys_curve[idx][1]);
	return 0;
}

/* Commit exactly one phase counter after a successful REG_2C transaction.
 * This is a local write completion. TXDATA_DONE is counted separately.
 */
static void opd_sc8547_vooc_commit_reply(struct opd_sc8547 *sc, u8 phase_cmd,
					 u8 previous_phase)
{
	if (sc->vooc_check_count) {
		sc->vooc_check_count--;
	} else if (sc->vooc_model_count) {
		sc->vooc_model_count--;
	} else if (sc->vooc_batt_sys) {
		if (!--sc->vooc_batt_sys) {
			sc->vooc_ask_cmd = VOOC_CMD_UNKNOWN;
			sc->vooc_fastchg_allow = true;
			sc->vooc_batt_sys_finished = true;
			dev_info(&sc->client->dev,
				 "vooc: batt_sys done, fastchg_allow set (model=0x%02x)\n",
				 sc->vooc_model_ver);
		}
	} else if (previous_phase == phase_cmd && sc->vooc_ask_cmd == phase_cmd) {
		return;
	}
	sc->vooc_progress_ts = jiffies;
}

static int opd_sc8547_vooc_configure_grant(struct opd_sc8547 *sc)
{
	u8 type = sc->vooc_adapter_type;
	int ret;

	if (type == ADAPTER_TYPE_SVOOC && !READ_ONCE(opd_vooc_svooc_authorized))
		return -EPERM;
	if (sc->vooc_grant_type == type &&
	    (!opd_vooc_auto_chg_en || type != ADAPTER_TYPE_SVOOC ||
	     sc->vooc_main_suspended))
		return 0;
	/*
	 * Only a charge-pump session takes the battery off the main charger.
	 * VOOC 2.0/3.0 are direct modes: the adapter keeps 5 V and the main
	 * charger carries the current, so suspending it here stops charging
	 * altogether.  Measured 2026-12-13: a VOOC 3.0 adapter granted, the
	 * charger was suspended, nothing could arm the pump at 5.2 V, and the
	 * session cycled grant/release every 2 s with the battery idle.
	 */
	if (opd_vooc_auto_chg_en && type == ADAPTER_TYPE_SVOOC) {
		ret = opd_sc8547_vooc_set_main_suspend(sc, true);
		if (ret)
			return ret;
	}
	if (type == ADAPTER_TYPE_VOOC20 || type == ADAPTER_TYPE_SVOOC) {
		u16 predata = type == ADAPTER_TYPE_SVOOC ?
			IS_VUBS_OK_PREDATA_SVOOC : IS_VUBS_OK_PREDATA_VOOC20;

		ret = opd_sc8547_write_word(sc, SC8547_REG_31, predata);
		if (ret)
			return ret;
	}
	ret = type == ADAPTER_TYPE_SVOOC ? opd_sc8547_svooc_hw_setting(sc) :
					   opd_sc8547_vooc_hw_setting(sc);
	if (ret)
		return ret;
	sc->vooc_grant_type = type;
	sc->vooc_progress_ts = jiffies;
	sc->vooc_switch_ts = jiffies;
	dev_info(&sc->client->dev, "vooc: ap_allow_fastchg type=%u main_suspended=%d\n",
		 type, sc->vooc_main_suspended);
	return 0;
}

static bool opd_sc8547_svooc_allow_ready(const struct opd_sc8547 *sc)
{
	/* Default-deny boost permission.  Even when an experiment explicitly
	 * authorizes it, do not put the allow bit on the wire from stale or
	 * implausible telemetry: a failed ADC read resets the session, and this
	 * gate keeps the grant refused until a fresh complete sample proves the
	 * battery and rail are in range.
	 */
	if (!READ_ONCE(opd_vooc_svooc_authorized))
		return false;
	if (!sc->vooc_telemetry_ts ||
	    time_after_eq(jiffies, sc->vooc_telemetry_ts + msecs_to_jiffies(500)))
		return false;
	if (sc->cp_vbat < NORMAL_VBAT_MIN ||
	    sc->cp_vbus < SVOOC_ALLOW_VBUS_MIN_MV ||
	    sc->cp_vbus > VOOC_CHG_EN_MAX_MV)
		return false;
	return opd_vooc_svooc_allow && sc->vooc_fastchg_allow &&
	       sc->vooc_batt_sys_finished && sc->vooc_model_ver &&
	       (sc->vooc_ident_seen || opd_vooc_allow_on_ask);
}

/* Vendor reply_adapter_mesg + the four VOOC20 command handlers. */
static int opd_sc8547_vooc_reply(struct opd_sc8547 *sc)
{
	u8 *tx0 = &sc->vooc_tx_buff[0];
	u8 *tx1 = &sc->vooc_tx_buff[1];
	u8 allow = sc->vooc_fastchg_allow ? BIT_ACTIVE : BIT_SLEEP;
	u8 previous_phase = sc->vooc_ask_cmd;
	u8 phase_cmd, wire_tx0;
	bool allow_fastchg;
	int ret;

	/* clear data bits, then stamp the inverted frame head */
	*tx0 &= ~TX0_DET_BIT3_TO_BIT7_MASK;
	*tx1 &= ~TX1_DET_BIT0_TO_BIT1_MASK;
	opd_sc8547_vooc_write_mesg(VOOC_INVERT_HEAD_MASK, tx0, sc->vooc_head);

	/* The verification exchange is a phone-driven phase: the adapter's next
	 * frames carry code nibbles, not commands, so the dispatcher stays
	 * pinned to ADAPTER_CHECK_COMMU_PROCESS until the code is complete.
	 */
	/*
	 * Not every adapter echoes: this one answers our identification reply by
	 * going straight on to ASK_BAT_MODEL / GET_BATT_VOL / IS_VUBS_OK.  A frame
	 * with a real command field therefore means the code was accepted, so end
	 * the echo phase instead of swallowing the next five protocol frames as
	 * nibbles (that is what made every run report "adapter check fail", with
	 * far assembled out of the ASK_BAT_MODEL / BATT_SYS payloads).
	 */
	if (sc->vooc_ask_cmd == VOOC_CMD_ADAPTER_CHECK_COMMU_PROCESS &&
	    !sc->vooc_check_count &&
	    (u8)((sc->vooc_last_rx & VOOC_MESG_READ_MASK) >> 1)) {
		sc->vooc_check_count = 1;
		sc->vooc_check_ok = true;
		sc->vooc_ask_cmd =
			(u8)((sc->vooc_last_rx & VOOC_MESG_READ_MASK) >> 1);
	}

	/*
	 * Vendor send_mesg_to_adapter() (oplus_ap_voocphy.c:3554-3559) pins the
	 * ask_cmd dispatcher while a multi-frame phase is in flight, so a stray
	 * command between two phase frames cannot overwrite the phase state.
	 * Missing ASK_BATT_SYS here let GET_BATT_VOL / IS_VUBS_OK walk over the
	 * curve replay: vooc_batt_sys kept counting while ask_cmd moved on, so
	 * the six curve rows never completed and "batt_sys done" never fired
	 * (cp3/cp4: cmd=0x0d seen 96/80 times, batt_sys done 0 times).
	 */
	if (sc->vooc_ask_cmd != VOOC_CMD_ADAPTER_CHECK_COMMU_PROCESS &&
	    sc->vooc_ask_cmd != VOOC_CMD_TELL_MODEL_PROCESS &&
	    sc->vooc_ask_cmd != VOOC_CMD_ASK_BATT_SYS_PROCESS)
		sc->vooc_ask_cmd = sc->vooc_adapter_mesg;

	phase_cmd = sc->vooc_ask_cmd;
	/*
	 * A different adapter profile is a real protocol change and must
	 * revoke the grant.  A fresh identification / tell_model / ask_bat_model
	 * from the same profile is routine: the adapter re-verifies the code
	 * after the curve, and the vendor dispatches those frames the same way
	 * whether or not the grant is up (oplus_ap_voocphy.c:3568).  Tearing the
	 * session down there made every post-grant 0x8a release the pump and the
	 * main-charger vote, so the adapter looped instead of asking IS_VUBS_OK.
	 */
	if (sc->vooc_grant_type &&
	    sc->vooc_grant_type != sc->vooc_adapter_type)
		return -EPROTO;
	if (sc->vooc_ask_cmd != VOOC_CMD_IS_VUBS_OK)
		sc->vooc_isvbus_n = 0;

	switch (sc->vooc_ask_cmd) {
	case VOOC_CMD_ASK_FASTCHG_ORNOT:
		switch (sc->vooc_adapter_type) {
		case ADAPTER_TYPE_VOOC20:
			if (sc->vooc_next_cmd != VOOC_CMD_ASK_FASTCHG_ORNOT) {
				/*
				 * The adapter legitimately repeats 0xa8 when it has not
				 * yet accepted a frame; the vendor's copycat reset here
				 * tears down a session that is still making progress.
				 * Re-answer idempotently instead.
				 */
				sc->vooc_seq_mismatch++;
				dev_dbg(&sc->client->dev,
					"vooc: repeated ASK_FASTCHG (next=0x%02x), re-answering\n",
					sc->vooc_next_cmd);
			}
			opd_sc8547_vooc_write_mesg(TX0_DET_BIT3_TO_BIT7_MASK,
						   tx0, VOOC2_CIRCUIT_R_L_DEF | allow);
			opd_sc8547_vooc_write_mesg(TX1_DET_BIT0_TO_BIT1_MASK,
						   tx1, VOOC2_CIRCUIT_R_H_DEF);
			sc->vooc_next_cmd = allow ? VOOC_CMD_IS_VUBS_OK :
						  VOOC_CMD_ASK_FASTCHG_ORNOT;
			break;
		case ADAPTER_TYPE_VOOC30:
			/*
			 * A VOOC3-head ASK_FASTCHG means the adapter accepted the
			 * VOOC3 probe identity.  Keep answering with the "no VOOC3
			 * R" pattern, but only assert allow once it has asked
			 * twice (the first answer is the probe itself), otherwise
			 * the adapter re-asks forever.
			 */
			if (sc->vooc_vooc30_frames < 0xFF)
				sc->vooc_vooc30_frames++;
			allow = sc->vooc_fastchg_allow ? BIT_ACTIVE : BIT_SLEEP;
			opd_sc8547_vooc_write_mesg(TX0_DET_BIT3_TO_BIT7_MASK,
						   tx0, NO_VOOC3_CIRCUIT_R_L_DEF | allow);
			opd_sc8547_vooc_write_mesg(TX1_DET_BIT0_TO_BIT1_MASK,
						   tx1, NO_VOOC3_CIRCUIT_R_H_DEF);
			sc->vooc_next_cmd = allow ? VOOC_CMD_IS_VUBS_OK :
						  VOOC_CMD_ASK_FASTCHG_ORNOT;
			break;
		case ADAPTER_TYPE_SVOOC: {
			u8 r_l = opd_vooc_parallel ?
				NO_VOOC2_CIRCUIT_PARALLEL_R_L_DEF :
				NO_VOOC2_CIRCUIT_R_L_DEF;
			u8 r_h = opd_vooc_parallel ?
				NO_VOOC2_CIRCUIT_PARALLEL_R_H_DEF :
				NO_VOOC2_CIRCUIT_R_H_DEF;
			u8 sallow = opd_sc8547_svooc_allow_ready(sc);
			u8 allow_bit = (u8)clamp_val(opd_vooc_allow_bit, 0, 4);
			u8 allow_val = sallow ? (u8)(1u << allow_bit) : 0;
			/*
			 * Policy refusal is terminal for this attach: mark it once the
			 * adapter has identified itself, so the poll stops the handshake
			 * instead of restarting it every 5 s.
			 */
			if (!READ_ONCE(opd_vooc_svooc_authorized) &&
			    sc->vooc_ident_seen)
				sc->vooc_denied = true;
			/*
			 * Measured 2026-12-12 (cp4 vs cp5, same parameters, same
			 * adapter): the boost decision is made on the wire.  cp4 sent
			 * data 0x07 (R code | allow bit0, raw 39/00, wire 70/02) on the
			 * ASK_FASTCHG after batt_sys completed and the adapter boosted
			 * within 120 ms (5216 -> 7890 mV) and pumped 8.6-9.0 V for the
			 * rest of the session.  cp5 sent the neutral 0x04 (0x1002)
			 * there and the adapter re-asked ~26 times per 4.5 s and tore
			 * the session down every ~9 s.  So:
			 *   - first ASK_FASTCHG (identity round not yet seen): circuit-R
			 *     code alone (0x06), the probe answer;
			 *   - repeats before batt_sys done: neutral 0x04;
			 *   - after batt_sys done (sallow): R | allow bit, the boost
			 *     grant.
			 * allow_bit=0 (data bit0) matches the measured adapter; the
			 * parameter stays loadable for other adapters.
			 */
			u8 rsp;

			if (sc->vooc_vooc30_frames < 0xFF)
				sc->vooc_vooc30_frames++;
			/* A probe override cannot set the wire allow bit early. */
			if (sallow)
				rsp = r_l | allow_val;
			else if (sc->vooc_ident_seen)
				rsp = 0x04;
			else if (opd_vooc_force_r >= 0)
				rsp = opd_vooc_force_r & 0x1e;
			else
				rsp = r_l;
			opd_sc8547_vooc_write_mesg(TX0_DET_BIT3_TO_BIT7_MASK, tx0, rsp);
			opd_sc8547_vooc_write_mesg(TX1_DET_BIT0_TO_BIT1_MASK,
						   tx1, r_h);
			sc->vooc_rand_start = true;
			sc->vooc_next_cmd = sallow ? VOOC_CMD_IS_VUBS_OK :
						  VOOC_CMD_ASK_FASTCHG_ORNOT;
			VOOC_TRACE(sc,
				 "vooc: SVOOC ask_fastchg data=0x%02x (r=0x%02x/0x%02x allow=%u bit=%u val=%u ident_seen=%d)\n",
				rsp, r_l, r_h, sallow, allow_bit, allow_val,
				sc->vooc_ident_seen);
			break;
		}
		default:
			/* single-pump fallback (should not be reached) */
			opd_sc8547_vooc_write_mesg(TX0_DET_BIT3_TO_BIT7_MASK,
						   tx0, NO_VOOC2_CIRCUIT_R_L_DEF | allow);
			opd_sc8547_vooc_write_mesg(TX1_DET_BIT0_TO_BIT1_MASK,
						   tx1, NO_VOOC2_CIRCUIT_R_H_DEF);
			sc->vooc_next_cmd = allow ? VOOC_CMD_IS_VUBS_OK :
						  VOOC_CMD_ASK_FASTCHG_ORNOT;
			break;
		}
		break;
	case VOOC_CMD_IDENTIFICATION:
		sc->vooc_ident_seen = true;
		/* Identification starts the model and battery-curve exchange.
		 * SVOOC allow is granted only after its final curve row.
		 */
		opd_sc8547_vooc_handle_identification(sc);
		break;
	case VOOC_CMD_TELL_MODEL:
		opd_sc8547_vooc_handle_tell_model(sc);
		break;
	case VOOC_CMD_TELL_MODEL_PROCESS:
		opd_sc8547_vooc_handle_tell_model_process(sc);
		break;
	case VOOC_CMD_ASK_BAT_MODEL:
		opd_sc8547_vooc_handle_ask_bat_model(sc);
		break;
	case VOOC_CMD_ASK_BATT_SYS_PROCESS:
		ret = opd_sc8547_vooc_handle_batt_sys_process(sc);
		if (ret)
			return ret;
		break;
	case VOOC_CMD_ADAPTER_CHECK_COMMU_PROCESS:
		opd_sc8547_vooc_handle_check_commu(sc);
		break;
	case VOOC_CMD_IS_VUBS_OK:
		if (opd_vooc_isvbus_mode == 1) {
			/*
			 * Stock capture: REG_2C 0x7e02 on the burst opener, 0x1a02 on
			 * every frame after it.  Both words are what the chip puts on
			 * the wire, so the raw bytes are their 10-bit mirror: 0x7e02
			 * -> 0xf9/0x01 and 0x1a02 -> 0x32/0x01.  The 0x1a02 constant
			 * used to be written as 0x61/0x01, which is not the mirror of
			 * anything the stock phone sends.
			 */
			*tx0 = sc->vooc_isvbus_n ? 0x32 : 0xF9;
			*tx1 = 0x01;
			if (sc->vooc_isvbus_n < 0xff)
				sc->vooc_isvbus_n++;
			VOOC_TRACE(sc, "vooc: IS_VUBS_OK capture reply 0x%02x/0x%02x n=%u\n",
				 *tx0, *tx1, sc->vooc_isvbus_n);
			break;
		}
		if (opd_vooc_isvbus_mode == 2 && sc->vooc_isvbus_n == 0) {
			/*
			 * The burst opens with the "everything" answer the phone
			 * sends (REG_2C 0x7e02), which is what makes the adapter
			 * start raising the rail; the rest of the burst carries
			 * the real verdict plus the extra bit.
			 */
			*tx0 = 0xF9;
			*tx1 = 0x01;
			sc->vooc_isvbus_n = 1;
			VOOC_TRACE(sc, "vooc: IS_VUBS_OK burst opener 0x%02x/0x%02x\n",
				 *tx0, *tx1);
			break;
		}
		/* vendor oplus_voocphy_set_is_vbus_ok_predata(): latch the
		 * per-adapter pre-data word the chip emits for this frame.
		 * VOOC2-head adapters we locked to VOOC20 already get 0xa002
		 * in the ap_allow_fastchg branch.
		 */
		if (sc->vooc_adapter_type != ADAPTER_TYPE_VOOC20) {
			u16 predata = sc->vooc_adapter_type == ADAPTER_TYPE_SVOOC ?
				IS_VUBS_OK_PREDATA_SVOOC :
				IS_VUBS_OK_PREDATA_VOOC30;

			ret = opd_sc8547_write_word(sc, SC8547_REG_31, predata);
			if (ret)
				return ret;
			VOOC_TRACE(sc,
				 "vooc: IS_VUBS_OK predata 0x%04x (type=%u)\n",
				 predata, sc->vooc_adapter_type);
		}
		if (sc->vooc_adapter_type == ADAPTER_TYPE_VOOC20) {
			if (sc->vooc_next_cmd != VOOC_CMD_IS_VUBS_OK) {
				sc->vooc_seq_mismatch++;
				dev_dbg(&sc->client->dev,
					"vooc: IS_VUBS_OK out of sequence (next=0x%02x)\n",
					sc->vooc_next_cmd);
			} else {
				/* vendor pre-arm: bit3 active */
				opd_sc8547_vooc_write_mesg(TX0_DET_BIT3_MASK,
							   tx0, BIT_ACTIVE);
			}
		}
		sc->vooc_vbus_status = opd_sc8547_vooc_vbus_status(sc);
		if (opd_vooc_force_vbus_st >= 0)
			sc->vooc_vbus_status = opd_vooc_force_vbus_st;
		if (sc->vooc_vbus_status == VOOC_VBUS_HIGH) {
			opd_sc8547_vooc_write_mesg(TX0_DET_BIT4_MASK, tx0,
						   BIT_ACTIVE);
		} else if (sc->vooc_vbus_status == VOOC_VBUS_NORMAL) {
			opd_sc8547_vooc_write_mesg(TX0_DET_BIT4_MASK, tx0,
						   BIT_ACTIVE);
			opd_sc8547_vooc_write_mesg(TX0_DET_BIT5_MASK, tx0,
						   BIT_ACTIVE);
			opd_sc8547_vooc_write_mesg(TX0_DET_BIT3_MASK, tx0,
						   BIT_SLEEP);
			/* NORMAL must not bypass the arm retry backoff. */
			sc->vooc_next_cmd = VOOC_CMD_ASK_CURRENT_LEVEL;
		} else {
			opd_sc8547_vooc_write_mesg(TX0_DET_BIT5_MASK, tx0,
						   BIT_ACTIVE);
		}
		if (sc->vooc_adapter_type == ADAPTER_TYPE_SVOOC &&
		    sc->vooc_fastchg_allow && opd_vooc_allow_extra)
			opd_sc8547_vooc_write_mesg(TX0_DET_BIT3_TO_BIT7_MASK, tx0,
						   (u8)((tx0[0] >> 3) |
							opd_vooc_allow_extra));
		VOOC_TRACE(sc,
			 "vooc: IS_VUBS_OK vbus=%dmV vbat=%dmV status=%u tx0=0x%02x\n",
			 sc->cp_vbus, sc->cp_vbat, sc->vooc_vbus_status, *tx0);
		break;
	case VOOC_CMD_ASK_CURRENT_LEVEL:
		if (sc->vooc_adapter_type == ADAPTER_TYPE_VOOC20) {
			if (sc->vooc_next_cmd != VOOC_CMD_ASK_CURRENT_LEVEL) {
				sc->vooc_seq_mismatch++;
				dev_dbg(&sc->client->dev,
					"vooc: ASK_CURRENT out of sequence (next=0x%02x)\n",
					sc->vooc_next_cmd);
			}
			if (opd_vooc_dual_cp) {
				/* 3.75A: tx1 bits0/1 sleep, tx0 bit7 active */
				opd_sc8547_vooc_write_mesg(TX1_DET_BIT0_TO_BIT1_MASK,
							   tx1, 0);
				opd_sc8547_vooc_write_mesg(TX0_DET_BIT7_MASK,
							   tx0, BIT_ACTIVE);
			}
			/* single CP: keep the frame zeroed -> 3.0A */
			sc->vooc_next_cmd = VOOC_CMD_GET_BATT_VOL;
		} else {
			/* SVOOC/VOOC30: 7-bit current_expect scatter */
			u8 ce = opd_sc8547_vooc_cur_expect(sc);
			u8 v0 = ((ce >> 6) & 1) | (((ce >> 5) & 1) << 1) |
				(((ce >> 4) & 1) << 2) | (((ce >> 3) & 1) << 3) |
				(((ce >> 2) & 1) << 4);
			u8 v1 = ((ce >> 1) & 1) | ((ce & 1) << 1);

			opd_sc8547_vooc_write_mesg(TX0_DET_BIT3_TO_BIT7_MASK,
						   tx0, v0);
			opd_sc8547_vooc_write_mesg(TX1_DET_BIT0_TO_BIT1_MASK,
						   tx1, v1);
			VOOC_TRACE(sc,
				 "vooc: SVOOC ask_current expect=%u code=0x%02x/0x%02x\n",
				 ce, v0, v1);
		}
		break;
	case VOOC_CMD_GET_BATT_VOL:
		if (sc->vooc_adapter_type == ADAPTER_TYPE_VOOC20) {
			u8 dtl = 0, dth = 0;

			if (sc->vooc_next_cmd != VOOC_CMD_GET_BATT_VOL) {
				sc->vooc_seq_mismatch++;
				dev_dbg(&sc->client->dev,
					"vooc: GET_BATT_VOL out of sequence (next=0x%02x)\n",
					sc->vooc_next_cmd);
			}
			/* vendor refreshes bit3 with the allow state */
			opd_sc8547_vooc_write_mesg(TX0_DET_BIT3_MASK, tx0,
						    allow);
			if (opd_vooc_batt_soc > VOOC_SOC_HIGH &&
			    !sc->vooc_ask_vol_again) {
				/* high SOC: conservative first reply (~4320mV) */
				dtl = allow | 0x0e;
				dth = 0x01;
				sc->vooc_ask_vol_again = true;
			} else if (sc->cp_vbat > GET_BATT_VOL_LOW_MV) {
				s32 vbatt = (s32)sc->cp_vbat - GET_BATT_VOL_MV_BASE;

				vbatt /= GET_BATT_VOL_MV_DIV;
				if (vbatt > GET_BATT_VOL_MAX)
					vbatt = GET_BATT_VOL_MAX;
				dtl = (((vbatt >> 5) & 1) << 1) |
				      (((vbatt >> 4) & 1) << 2) |
				      (((vbatt >> 3) & 1) << 3) |
				      (((vbatt >> 2) & 1) << 4) | allow;
				dth = ((vbatt & 1) << 1) | ((vbatt >> 1) & 1);
			} else {
				/* vbatt too low: data_l = 0 */
				dtl = 0;
			}
			opd_sc8547_vooc_write_mesg(TX0_DET_BIT3_TO_BIT7_MASK,
						   tx0, dtl);
			opd_sc8547_vooc_write_mesg(TX1_DET_BIT0_TO_BIT1_MASK,
						   tx1, dth);
			sc->vooc_next_cmd = VOOC_CMD_GET_BATT_VOL;
		} else if (sc->vooc_need_change_current) {
			/*
			 * Vendor oplus_ap_voocphy.c:3260: the only way to make
			 * the adapter raise its current is to answer
			 * GET_BATT_VOL with the magic 0x1f/0x03; the adapter
			 * then issues ASK_CURRENT_LEVEL and takes the value we
			 * send there.  Without this the adapter never polls for
			 * a new current and the request keeps crawling unseen.
			 */
			sc->vooc_need_change_current--;
			opd_sc8547_vooc_write_mesg(TX0_DET_BIT3_TO_BIT7_MASK,
						   tx0, 0x1f);
			opd_sc8547_vooc_write_mesg(TX1_DET_BIT0_TO_BIT1_MASK,
						   tx1, 0x03);
			VOOC_TRACE(sc,
				 "vooc: request current change (left=%u req=%u)\n",
				 sc->vooc_need_change_current,
				 sc->cur_req);
		} else {
			/* non-VOOC20: 7-bit (vbatt-3404)/10 encoding */
			u8 vbatt, dtl, dth;
			s32 est = opd_sc8547_vooc_batt_vol_est(sc);
			s32 max = (VBATT_MAX_FOR_ADAPTER -
				     VBATT_BASE_FOR_ADAPTER) / VBATT_DIV_FOR_ADAPTER;
			s32 code;

			/*
			 * Clamp in a signed value first: the code is 0 whenever
			 * the estimate is below VBATT_BASE_FOR_ADAPTER (the
			 * 5 V case), and an unsigned intermediate turns -91
			 * into 165 and then the 125 maximum instead.
			 */
			if (est <= VBATT_BASE_FOR_ADAPTER)
				code = 0;
			else if (est >= VBATT_MAX_FOR_ADAPTER)
				code = max;
			else
				code = (est - VBATT_BASE_FOR_ADAPTER) /
				       VBATT_DIV_FOR_ADAPTER;
			vbatt = (u8)code;
			if (opd_vooc_force_vbatt >= 0)
				vbatt = opd_vooc_force_vbatt;
			dtl = ((vbatt >> 6) & 1) | (((vbatt >> 5) & 1) << 1) |
			      (((vbatt >> 4) & 1) << 2) | (((vbatt >> 3) & 1) << 3) |
			      (((vbatt >> 2) & 1) << 4);
			dth = ((vbatt >> 1) & 1) | ((vbatt & 1) << 1);
			opd_sc8547_vooc_write_mesg(TX0_DET_BIT3_TO_BIT7_MASK,
						   tx0, dtl);
			opd_sc8547_vooc_write_mesg(TX1_DET_BIT0_TO_BIT1_MASK,
						   tx1, dth);
			VOOC_TRACE(sc,
				 "vooc: SVOOC get_batt_vol est=%dmV vbat=%dmV code=%u 0x%02x/0x%02x\n",
				 opd_sc8547_vooc_batt_vol_est(sc),
				 sc->cp_vbat, vbatt, dtl, dth);
		}
		break;
	default:
		break;
	}

	/* send_tx converts the reply in place; the vendor tests bit 6 of
	 * that wire-format TX0 after conversion.
	 */
	ret = opd_sc8547_vooc_send_tx(sc, phase_cmd, &wire_tx0);
	if (ret)
		return ret;
	opd_sc8547_vooc_commit_reply(sc, phase_cmd, previous_phase);
	if (phase_cmd != VOOC_CMD_ASK_FASTCHG_ORNOT)
		return 0;

	allow_fastchg = sc->vooc_fastchg_allow && (wire_tx0 & AP_ALLOW_FASTCHG);
	if (sc->vooc_adapter_type == ADAPTER_TYPE_SVOOC)
		allow_fastchg = allow_fastchg && opd_sc8547_svooc_allow_ready(sc);
	if (!allow_fastchg)
		return sc->vooc_grant_type ? -EPROTO : 0;
	return opd_sc8547_vooc_configure_grant(sc);
}

/*
 * Judge a pending REG_07 arm once the latch grace window has passed.
 *
 * This used to run from the frame path only, so an adapter that went quiet
 * right after the arm frame never had its enable judged: chg_en stayed false,
 * the failure counter never advanced, and the session sat on a dead enable
 * until the switch timeout killed it.  The health tick runs on a timer, so it
 * judges the arm too instead of depending on the next reception.
 */
static void opd_sc8547_vooc_judge_arm(struct opd_sc8547 *sc)
{
	u8 r07 = 0, r06 = 0;
	int ret;

	if (!sc->chg_arm_pending ||
	    !time_after(jiffies, sc->chg_arm_ts +
		       msecs_to_jiffies(VOOC_CHG_EN_GRACE_MS)))
		return;

	sc->chg_arm_pending = false;
	ret = opd_sc8547_pump_check(sc, &r07, &r06);
	dev_info(&sc->client->dev,
		 "vooc: chg_enable vbus=%dmV ret=%d reg07=0x%02x reg06=0x%02x sw=%u\n",
		 sc->cp_vbus, ret, r07, r06,
		 !!(r06 & SC8547_CP_SWITCHING_STAT));
	/*
	 * CHG_EN latched is not enough: the switching stage is what carries
	 * current.  Only claim the pump is on once REG_06 bit2 says it is
	 * converting; otherwise the next arm retries with a fresh edge instead
	 * of sitting on a dead enable.
	 */
	if (ret >= 0 && (r07 & SC8547_CHG_EN) &&
	    (r06 & SC8547_CP_SWITCHING_STAT)) {
		sc->chg_en = true;
		sc->chg_fail_count = 0;
	} else if (sc->chg_fail_count < 0xff) {
		sc->chg_fail_count++;
	}
}

/* Vendor get_mesg_from_adapter: frame-head decode, adapter-type detection
 * (VOOC2-head frames are first answered with the VOOC30 probe pattern three
 * times, then locked to VOOC20), and the FIRST_FRAME (0xa8) gate.
 */
static void opd_sc8547_vooc_handle_frame(struct opd_sc8547 *sc, u8 rx)
{
	u8 head = (rx & VOOC_HEAD_MASK) >> VOOC_HEAD_SHIFT;
	u8 move = (rx & VOOC_MOVE_HEAD_MASK) >> VOOC_MOVE_HEAD_SHIFT;
	u8 cmd;
	int ret;

	/* vendor quirk: head==VOOC2 && move==VOOC3 -> prefer vooc_head */
	if (head == VOOC2_HEAD && move == VOOC3_HEAD)
		move = 0;

	/*
	 * Adapter-side session restart.  The genuine re-probe is FIRST_FRAME
	 * 0xa8 arriving while a session is already running: the adapter tore
	 * the link down and started over (measured 2026-12-12: it abandons a
	 * collapsed rail, then re-probes ~48 s later with 0xa8).  The stale
	 * ident_seen / fastchg_allow would answer that fresh probe with R|allow
	 * (0x07) instead of the R code alone, and the adapter re-asks
	 * ASK_FASTCHG forever (1711 x 0x88) because it never gets the
	 * identification round a new session expects.  Reset to a fresh
	 * handshake so the probe is answered cleanly.
	 *
	 * Only 0xa8 counts.  0x88 (VOOC_FIRST_FRAME_SVOOC) is the *normal*
	 * SVOOC ASK_FASTCHG frame the adapter repeats throughout a live session
	 * (probe, boost grant, storms); treating it as a re-probe reset the
	 * session on every ask_fastchg and it never advanced past batt_sys.
	 */
	if (rx == VOOC_FIRST_FRAME && sc->vooc_start_valid_frame) {
		dev_info(&sc->client->dev,
			 "vooc: adapter re-probe rx=0x%02x mid-session, restarting handshake\n",
			 rx);
		/* Not after the high-SOC exit: this adapter re-probes by itself
		 * while the main charger owns the port, and answering it would hand
		 * the DPDM straight back to the pump we just retired.
		 */
		if (sc->vooc_retired || sc->vooc_denied)
			return;
		if (opd_sc8547_vooc_reset_state(sc))
			return;
	}

	if (sc->vooc_wait_probe) {
		if (rx != VOOC_FIRST_FRAME && rx != VOOC_FIRST_FRAME_SVOOC &&
		    rx != (VOOC3_HEAD << VOOC_HEAD_SHIFT | VOOC_CMD_ASK_FASTCHG_ORNOT << 1))
			return;
		sc->vooc_wait_probe = false;
	}

	/* FIRST_FRAME gate.  The vendor only takes 0xa8, which is what a freshly
	 * plugged adapter sends.  A driver reload does not reset the adapter, so
	 * it stays bound to whatever profile the last session left it in and
	 * answers with a normal frame of that profile (0x88 for SVOOC, 0x68 for
	 * VOOC30).  Accept any frame whose head decodes to a known profile, and
	 * keep the ignore/reset path for genuinely garbage bytes.
	 */
	if (!sc->vooc_start_valid_frame) {
		bool known_head = head == SVOOC_HEAD || move == SVOOC_HEAD ||
				  head == VOOC3_HEAD || move == VOOC3_HEAD ||
				  head == VOOC2_HEAD || move == VOOC2_HEAD;

		if (rx == VOOC_FIRST_FRAME || rx == VOOC_FIRST_FRAME_SVOOC ||
		    known_head) {
			sc->vooc_start_valid_frame = true;
		} else if (sc->vooc_ignore_count < VOOC_MAX_IGNORE) {
			sc->vooc_ignore_count++;
			dev_info(&sc->client->dev,
				 "vooc: ignore abnormal first frame rx=0x%02x\n", rx);
			return;
		} else {
			dev_warn(&sc->client->dev,
				 "vooc: first frame never valid, reset\n");
			opd_sc8547_vooc_reset_state(sc);
			return;
		}
	}

	if (rx == VOOC_FIRST_FRAME && !opd_vooc_force_type && opd_vooc_probe_svooc) {
		/* Probe answered as SVOOC; the adapter then switches to 0x8x/0x9x
		 * frames of its own accord.  Keep allow clear: the grant still
		 * waits for identification, model and the curve rows.
		 */
		sc->vooc_move_head = false;
		sc->vooc_head = SVOOC_INVERT_HEAD;
		sc->vooc_adapter_type = ADAPTER_TYPE_SVOOC;
		sc->vooc_ask_vooc3_detect = false;
		sc->vooc_detect_count = 0;
	} else if (head == SVOOC_HEAD || move == SVOOC_HEAD) {
		sc->vooc_move_head = (move == SVOOC_HEAD);
		sc->vooc_head = SVOOC_INVERT_HEAD;
		sc->vooc_adapter_type = ADAPTER_TYPE_SVOOC;
	} else if (head == VOOC3_HEAD || move == VOOC3_HEAD) {
		sc->vooc_move_head = (move == VOOC3_HEAD);
		sc->vooc_head = VOOC3_INVERT_HEAD;
		sc->vooc_adapter_type = ADAPTER_TYPE_VOOC30;
	} else if (head == VOOC2_HEAD || move == VOOC2_HEAD) {
		sc->vooc_move_head = (move == VOOC2_HEAD);
		if (sc->vooc_detect_count) {
			/* still probing as VOOC30 */
			sc->vooc_detect_count--;
			sc->vooc_adapter_type = ADAPTER_TYPE_VOOC30;
			sc->vooc_head = VOOC3_INVERT_HEAD;
		} else if (!sc->vooc_ask_vooc3_detect) {
			/* first VOOC2-head frame: probe as VOOC30 */
			sc->vooc_ask_vooc3_detect = true;
			sc->vooc_detect_count = 3;
			sc->vooc_fastchg_allow = false;
			sc->vooc_adapter_type = ADAPTER_TYPE_VOOC30;
			sc->vooc_head = VOOC3_INVERT_HEAD;
		} else {
			/* probe exhausted: confirm VOOC20 */
			sc->vooc_adapter_type = ADAPTER_TYPE_VOOC20;
			sc->vooc_head = VOOC2_INVERT_HEAD;
			sc->vooc_fastchg_allow = true;
		}
	} else if (sc->vooc_ask_cmd == VOOC_CMD_ADAPTER_CHECK_COMMU_PROCESS &&
		   sc->vooc_check_count) {
		/*
		 * The echo round carries code nibbles in frames that do not
		 * decode to a profile head (the adapter shifts them into the
		 * data bits).  They are not garbage: the check handler has to
		 * see them, or the round is thrown away and the adapter starts
		 * the whole negotiation again.
		 */
		sc->vooc_move_head = (move == SVOOC_HEAD);
	} else {
		bool multiframe =
			sc->vooc_ask_cmd == VOOC_CMD_ADAPTER_CHECK_COMMU_PROCESS ||
			sc->vooc_ask_cmd == VOOC_CMD_TELL_MODEL_PROCESS ||
			sc->vooc_ask_cmd == VOOC_CMD_ASK_BATT_SYS_PROCESS;

		sc->vooc_head_err_count++;
		dev_warn(&sc->client->dev,
			 "vooc: unknown frame head rx=0x%02x (head=%u move=%u), err %u\n",
			 rx, head, move, sc->vooc_head_err_count);
		if (multiframe) {
			dev_warn(&sc->client->dev,
				 "vooc: resetting invalid multi-frame phase 0x%02x\n",
				 sc->vooc_ask_cmd);
			opd_sc8547_vooc_reset_state(sc);
			return;
		}
		if (sc->vooc_head_err_count >= VOOC_HEAD_ERR_NUM) {
			dev_info(&sc->client->dev,
				 "vooc: head errors, reset negotiation\n");
			opd_sc8547_vooc_reset_state(sc);
		}
		return;
	}

	sc->vooc_head_err_count = 0;
	sc->vooc_last_frame_ts = jiffies;

	/* Optional identity override: advertise a fixed adapter profile instead
	 * of running the vendor VOOC3 probe dance.  Lets a 67W adapter be asked
	 * for the SVOOC profile (R code 0x06) without rebuilding.
	 */
	if (opd_vooc_force_type > 0) {
		sc->vooc_detect_count = 0;
		sc->vooc_ask_vooc3_detect = true;
		/*
		 * Do not pre-grant allow here.  Stock answers the first
		 * ASK_FASTCHG with the R code alone and only asserts allow after
		 * ask_bat_model / batt_sys has finished (the path that sets
		 * vooc_fastchg_allow further below).  Granting it on frame one
		 * makes the adapter re-ask forever: it never gets to send the
		 * identification / model / batt_sys frames that must come first.
		 */
		switch (opd_vooc_force_type) {
		case ADAPTER_TYPE_SVOOC:
			sc->vooc_adapter_type = ADAPTER_TYPE_SVOOC;
			sc->vooc_head = SVOOC_INVERT_HEAD;
			if (!sc->vooc_batt_sys_finished)
				sc->vooc_fastchg_allow = false;
			break;
		case ADAPTER_TYPE_VOOC30:
			sc->vooc_adapter_type = ADAPTER_TYPE_VOOC30;
			sc->vooc_head = VOOC3_INVERT_HEAD;
			break;
		default:
			sc->vooc_adapter_type = ADAPTER_TYPE_VOOC20;
			sc->vooc_head = VOOC2_INVERT_HEAD;
			break;
		}
	}

	cmd = sc->vooc_move_head ?
		opd_sc8547_vooc_read_mesg(VOOC_MESG_MOVE_READ_MASK, rx) :
		opd_sc8547_vooc_read_mesg(VOOC_MESG_READ_MASK, rx);
	sc->vooc_adapter_mesg = cmd;
	if (cmd != VOOC_CMD_ASK_FASTCHG_ORNOT)
		sc->vooc_adv_count++;

	VOOC_TRACE(sc,
		 "vooc: frame rx=0x%02x type=%u move=%u cmd=0x%02x (probe=%u count=%u allow=%d)\n",
		 rx, sc->vooc_adapter_type, sc->vooc_move_head, cmd,
		 sc->vooc_ask_vooc3_detect, sc->vooc_detect_count,
		 sc->vooc_fastchg_allow);

	/*
	 * Reply FIRST, with the telemetry cached from the previous frame.
	 * The vendor answers inside the IRQ thread within ~1.5 ms
	 * (EXEC_TIME_THR=1500, oplus_ap_voocphy.c:3731) and only refreshes the
	 * ADC / runs the pump afterwards (update_data at :4247, hw_setting in
	 * svooc_commu after adapter_commu).  Doing update_data + cur_tick +
	 * the 1-2 ms arm sleep BEFORE writing REG_2C pushed our reply past the
	 * adapter's deadline and intermittently dropped the session into the
	 * 0x04 re-probe loop.  VBUS moves in 80 mV steps, so a one-frame-old
	 * reading is plenty for the LOW/NORMAL/HIGH verdict.
	 */
	if (opd_vooc_tx_delay_ms > 0)
		usleep_range(opd_vooc_tx_delay_ms * 1000,
			     opd_vooc_tx_delay_ms * 1000 + 200);
	ret = opd_sc8547_vooc_reply(sc);
	if (ret) {
		dev_warn_ratelimited(&sc->client->dev,
			"vooc: phase=0x%02x rx=0x%02x failed (%d), resetting\n",
			sc->vooc_ask_cmd, rx, ret);
		opd_sc8547_vooc_reset_state(sc);
		return;
	}

	/* Reply first, but never arm, ramp or feed the watchdog on stale ADC
	 * data. Drop a live grant on a failed read or implausible battery ADC.
	 */
	ret = opd_sc8547_update_data(sc);
	if (ret || (sc->vooc_main_suspended && sc->cp_vbat < NORMAL_VBAT_MIN)) {
		dev_warn_ratelimited(&sc->client->dev,
				     "vooc: invalid telemetry (%d vbat=%dmV), resetting\n",
				     ret, sc->cp_vbat);
		opd_sc8547_vooc_reset_state(sc);
		return;
	}
	if (!sc->vooc_grant_type || !sc->vooc_main_suspended)
		return;
	if (sc->chg_en && sc->cp_vbus >= 6000)
		sc->vooc_switch_ts = jiffies;

	/*
	 * Close the charge-pump forward path once the adapter has stepped VBUS
	 * up, whichever frame we happen to be answering: a 2:1 pump is a
	 * current source in practice and pulls the rail down to 2*vbatt on its
	 * own, which is what makes the voltage verdict settle on NORMAL.
	 */
	opd_sc8547_vooc_cur_tick(sc);

	/*
	 * Verdict: the arm frame only writes REG_07 = 0x80, and the latch is not
	 * readable until the grace window has passed, so the judgement is shared
	 * with the health tick rather than run on this frame.
	 */
	opd_sc8547_vooc_judge_arm(sc);

	/* Preserve the profile's 1 s hardware watchdog during the arm grace. */
	if ((sc->chg_en || sc->chg_arm_pending) &&
	    time_after_eq(jiffies, sc->wd_ts + msecs_to_jiffies(500))) {
		u8 wd = sc->vooc_grant_type == ADAPTER_TYPE_SVOOC ?
			SC8547_WD_ROW : SC8547_VOOC_WD_ROW;

		if (opd_sc8547_write_byte(sc, SC8547_REG_09, wd)) {
			opd_sc8547_vooc_reset_state(sc);
			return;
		}
		sc->wd_ts = jiffies;
	}

	/*
	 * While the pump conducts, nothing else in the trace path fires: the arm
	 * verdict only prints after an arm, so a mid-charge trip (VBAT_OVP clears
	 * CHG_EN by itself) leaves no evidence at all.  One line a second is
	 * enough to see the rail, the ADC pair and the two status registers.
	 */
	if (sc->chg_en &&
	    time_after(jiffies, sc->stat_ts + msecs_to_jiffies(1000))) {
		u8 s06 = 0, s07 = 0, s09 = 0;

		sc->stat_ts = jiffies;
		sc->chg_en = false;
		/*
		 * Re-read the pair here instead of trusting the flag: this is the
		 * only place that notices the chip dropping out on its own.
		 */
		if (opd_sc8547_pump_check(sc, &s07, &s06) >= 0 &&
		    (s07 & SC8547_CHG_EN) && (s06 & SC8547_CP_SWITCHING_STAT)) {
			sc->chg_en = true;
			opd_sc8547_read_byte(sc, SC8547_REG_09, &s09);
			dev_info(&sc->client->dev,
				 "vooc: pumping vbus=%dmV vbat=%dmV ichg=%dmA req=%u reg06=0x%02x reg09=0x%02x\n",
				 sc->cp_vbus, sc->cp_vbat, sc->cp_ichg,
				 sc->cur_req, s06, s09);
		} else {
			dev_warn(&sc->client->dev,
				 "vooc: pump dropped out vbus=%dmV vbat=%dmV reg07=0x%02x reg06=0x%02x\n",
				 sc->cp_vbus, sc->cp_vbat, s07, s06);
		}
	}

	/*
	 * Repeated failed verdicts widen the retry spacing (100 ms, 200, 400,
	 * then 800 ms): re-arming every 100 ms at a rail the pump cannot
	 * convert only keeps the adapter's session on edge.
	 */
	if (opd_vooc_trace && !sc->chg_en)
		VOOC_TRACE(sc,
			   "vooc: arm gate auto=%d en=%d pend=%d vbus=%dmV fail=%u chg_ts=%lu\n",
			   opd_vooc_auto_chg_en, sc->chg_en,
			   sc->chg_arm_pending, sc->cp_vbus,
			   sc->chg_fail_count, sc->chg_en_ts);
	if (opd_vooc_auto_chg_en && !sc->chg_en && !sc->chg_arm_pending &&
	    !sc->vooc_parked && !sc->vooc_retired && !sc->vooc_denied &&
	    sc->cp_vbus >= VOOC_CHG_EN_MIN_MV && sc->cp_vbus <= VOOC_CHG_EN_MAX_MV &&
	    (!sc->chg_en_ts ||
	     time_after_eq(jiffies, sc->chg_en_ts +
			   msecs_to_jiffies(VOOC_CHG_EN_RETRY_MS <<
					    min_t(u8, sc->chg_fail_count, 3))))) {
		sc->chg_en_ts = jiffies;
		ret = opd_sc8547_set_chg_enable(sc, false);
		if (!ret) {
			usleep_range(1000, 2000);
			ret = opd_sc8547_set_chg_enable(sc, true);
		}
		if (ret) {
			dev_warn(&sc->client->dev, "vooc: pump arm failed: %d\n", ret);
			opd_sc8547_vooc_reset_state(sc);
			return;
		}
		sc->chg_arm_pending = true;
		sc->chg_arm_ts = jiffies;
		sc->wd_ts = jiffies;
		sc->vooc_health_ts = jiffies;
	}
}

/*
 * Read one frame from REG_2E and dispatch it.  Reading REG_2E clears the RX
 * flag, so a frame is consumed exactly once whether the interrupt handler or
 * the fallback poll got here first.
 */
static void opd_sc8547_vooc_service(struct opd_sc8547 *sc)
{
	u8 buf[2];

	lockdep_assert_held(&sc->vooc_lock);
	if (sc->vooc_pending_rx[1] & RXDATA_DONE_FLAG_MASK) {
		memcpy(buf, sc->vooc_pending_rx, sizeof(buf));
		sc->vooc_pending_rx[1] = 0;
	} else if (opd_sc8547_vooc_read_status(sc, buf)) {
		return;
	}

	sc->adapter_info = buf[0] | (buf[1] << 8);
	/* Repeated bytes can be separate frames. Trust the RX flag alone. */
	if (!(buf[1] & RXDATA_DONE_FLAG_MASK))
		return;
	sc->vooc_last_rx = buf[0];
	if (opd_vooc_frame_log) {
		ktime_t now = ktime_get();
		u64 gap = sc->vooc_frame_ts ?
			  ktime_us_delta(now, sc->vooc_frame_ts) : 0;

		dev_info(&sc->client->dev,
			 "vooc: f rx=0x%02x flag=0x%02x gap=%lluus cnt=%u ask=0x%02x\n",
			 buf[0], buf[1], gap, sc->vooc_check_count, sc->vooc_ask_cmd);
		sc->vooc_frame_ts = now;
	}
	opd_sc8547_vooc_handle_frame(sc, buf[0]);
}

static int opd_sc8547_vooc_map_irq(void)
{
	struct device_node *pio;
	struct irq_domain *dom;
	int irq;

	if (opd_vooc_irq_gpio <= 0)
		return 0;
	pio = of_find_compatible_node(NULL, NULL, "mediatek,mt6897-pinctrl");
	if (!pio)
		return 0;
	dom = irq_find_host(pio);
	of_node_put(pio);
	if (!dom)
		return 0;
	irq = irq_create_mapping(dom, opd_vooc_irq_gpio);
	return irq;
}

static irqreturn_t opd_sc8547_vooc_irq(int irq, void *data)
{
	struct opd_sc8547 *sc = data;

	guard(mutex)(&sc->vooc_lock);
	if (sc->suspended || !sc->vooc_negotiating)
		return IRQ_HANDLED;

	sc->vooc_irq_count++;
	sc->vooc_irq_ts = jiffies;
	opd_sc8547_vooc_service(sc);
	if (sc->vooc_pending_rx[1] & RXDATA_DONE_FLAG_MASK)
		mod_delayed_work(system_percpu_wq, &sc->vooc_work, 0);
	return IRQ_HANDLED;
}

/* All transitions run under vooc_lock. Never wait for work holding it. */
static int opd_sc8547_vooc_stop(struct opd_sc8547 *sc)
{
	int off, ret;

	lockdep_assert_held(&sc->vooc_lock);
	cancel_delayed_work(&sc->vooc_work);
	sc->vooc_restart_pending = false;
	opd_sc8547_vooc_clear_session(sc);
	off = opd_sc8547_write_byte(sc, SC8547_REG_2B, 0x00);
	ret = opd_sc8547_vooc_disable_pump(sc);
	opd_sc8547_set_dpdm_route(sc, false);
	sc->hs_state = HS_IDLE;
	sc->protocol_on = false;
	ret = ret ?: off;
	sc->vooc_stop_pending = !!ret;
	if (ret) {
		dev_err_ratelimited(&sc->client->dev,
				    "vooc: shutdown incomplete (%d), main_suspended=%d\n",
				    ret, sc->vooc_main_suspended);
		if (!sc->suspended)
			mod_delayed_work(system_percpu_wq, &sc->vooc_work,
					 msecs_to_jiffies(100));
	}
	return ret;
}

/* The power supply core invokes this blocking notifier from changed_work.
 * Drain the old session on a detach even if a new attach follows at once.
 */
static int opd_sc8547_vooc_read_soc(struct opd_sc8547 *sc);

static int opd_sc8547_vbus_notify(struct notifier_block *nb,
				  unsigned long event, void *ptr)
{
	struct opd_sc8547 *sc = container_of(nb, struct opd_sc8547, vbus_nb);
	union power_supply_propval val;

	if (event != PSY_EVENT_PROP_CHANGED || ptr != sc->usb_psy)
		return NOTIFY_OK;

	guard(mutex)(&sc->vooc_lock);
	if (power_supply_get_property(sc->usb_psy, POWER_SUPPLY_PROP_ONLINE, &val) ||
	    sc->vbus_online == !!val.intval)
		return NOTIFY_OK;
	sc->vbus_online = !!val.intval;
	sc->boost_restarts = 0;
	if (sc->suspended)
		return NOTIFY_OK;
	if (!sc->vbus_online) {
		sc->vbus_offline_ts = jiffies;
		if (sc->vooc_negotiating &&
		    sc->vooc_grant_type == ADAPTER_TYPE_SVOOC &&
		    sc->vooc_parked && !sc->vooc_retired && !sc->vooc_denied) {
			/* The adapter ends its parked rail with a port toggle: VBUS drops
			 * for about a second while tcpm re-toggles.  Switching DPDM back
			 * to the SoC here tears the session down and hands the USB PHY a
			 * full re-enumeration.  Keep DPDM on the pump side, stop any stale
			 * conversion, and let a returning rail resume the handshake.
			 */
			if (sc->chg_en || sc->vooc_main_suspended)
				opd_sc8547_vooc_disable_pump(sc);
			sc->vooc_restart_pending = false;
			sc->vooc_vbus_gap_ts = jiffies;
			mod_delayed_work(system_percpu_wq, &sc->vooc_work,
					 msecs_to_jiffies(VOOC_PARK_GAP_MS));
		} else {
			opd_sc8547_vooc_stop(sc);
		}
	} else if (sc->vooc_negotiating && sc->vooc_vbus_gap_ts) {
		/* The parked rail returned: the adapter restarted its side across the
		 * port toggle, so re-arm the handshake where the DPDM already is.
		 * restart_session() re-applies the pump-side route (it is already
		 * there) and never hands the DPDM back to the SoC.
		 */
		sc->vooc_vbus_gap_ts = 0;
		dev_info(&sc->client->dev,
			 "vooc: parked rail back, re-arming handshake on the pump side\n");
		sc->vbus_attach_count++;
		sc->vooc_restart_pending = true;
		mod_delayed_work(system_percpu_wq, &sc->vooc_work,
				 msecs_to_jiffies(300));
	} else if (!sc->vooc_negotiating) {
		if (sc->vooc_denied) {
			/*
			 * Our own denied stop switches DPDM back to the SoC and can
			 * blink USB ONLINE without the cable moving.  Keep the
			 * refusal across a blink; only a real unplug (offline for
			 * longer than a blink) or enabling authorization earns a
			 * fresh identification exchange.
			 */
			if (!READ_ONCE(opd_vooc_svooc_authorized) &&
			    (!sc->vbus_offline_ts ||
			     time_before(jiffies, sc->vbus_offline_ts +
					 msecs_to_jiffies(VOOC_DENY_BLINK_MS))))
				return NOTIFY_OK;
			dev_info(&sc->client->dev,
				 "vooc: new attach, clearing SuperVOOC refusal\n");
			sc->vooc_denied = false;
		}
		/* The high-SOC exit is not cleared by the attach edge alone: our
		 * own handover switches DPDM and the tcpm re-negotiates the port,
		 * so ONLINE blinks without anyone touching the cable, and a replug
		 * at 95% only leads the adapter to abandon the rail again a few
		 * seconds later.  It clears when the battery has come back down
		 * below the exit threshold, which is the first moment SVOOC is
		 * worth negotiating again.  The main charger tops the pack off in
		 * the meantime at 5 V, which is all a nearly full cell takes.
		 */
		if (sc->vooc_retired) {
			int soc;

			if (!opd_sc8547_vooc_read_soc(sc) &&
			    (soc = sc->vooc_soc) > 0 &&
			    soc < opd_vooc_exit_soc - VOOC_EXIT_SOC_HYST) {
				dev_info(&sc->client->dev,
					 "vooc: SOC back down to %d%%, high-SOC exit cleared\n",
					 soc);
				sc->vooc_retired = false;
				sc->vooc_retiring = false;
			} else {
				return NOTIFY_OK;
			}
		}
		sc->vbus_attach_count++;
		/* Let the attach edge settle before pulsing the PHY. */
		sc->vooc_restart_pending = true;
		mod_delayed_work(system_percpu_wq, &sc->vooc_work,
				 msecs_to_jiffies(300));
	}
	return NOTIFY_OK;
}

static unsigned int opd_sc8547_vooc_poll_delay_ms(struct opd_sc8547 *sc)
{
	unsigned long irq_ts = sc->vooc_irq_ts;
	unsigned int poll_ms = max(opd_vooc_poll_ms, 1);

	if (sc->vooc_pending_rx[1] & RXDATA_DONE_FLAG_MASK)
		return 0;

	if (sc->irq > 0 && irq_ts &&
	    time_before(jiffies,
			irq_ts + msecs_to_jiffies(500)))
		return 20;

	return min_t(unsigned int, poll_ms, VOOC_POLL_MS);
}

static int opd_sc8547_vooc_start(struct opd_sc8547 *sc)
{
	int ret;

	lockdep_assert_held(&sc->vooc_lock);
	if (sc->suspended)
		return -EBUSY;
	sc->vooc_restart_pending = false;
	opd_sc8547_vooc_clear_session(sc);
	ret = opd_sc8547_vooc_disable_pump(sc);
	if (ret)
		goto fail;
	opd_sc8547_set_dpdm_route(sc, true);
	ret = opd_sc8547_init_vooc(sc);
	if (ret)
		goto fail;
	/* Without live ADC samples the voltage verdict stays LOW. */
	ret = opd_sc8547_set_adc_enable(sc, true);
	if (ret)
		goto fail;
	ret = opd_sc8547_write_byte(sc, SC8547_REG_04, opd_vooc_vbus_ovp);
	if (ret)
		goto fail;
	ret = opd_sc8547_send_handshake(sc);
	if (ret)
		goto fail;
	sc->hs_state = HS_WAIT;
	sc->protocol_on = true;
	sc->vooc_stop_pending = false;
	sc->vooc_negotiating = true;

	/* battery SOC drives the current request we advertise */
	if (!sc->vooc_batt_psy)
		sc->vooc_batt_psy = power_supply_get_by_name("mt6375-battery");
	if (sc->vooc_batt_psy) {
		union power_supply_propval val = { 0 };

		if (power_supply_get_property(sc->vooc_batt_psy,
					      POWER_SUPPLY_PROP_CAPACITY, &val) == 0)
			sc->vooc_soc = val.intval;
	}

	mod_delayed_work(system_percpu_wq, &sc->vooc_work,
			 msecs_to_jiffies(opd_sc8547_vooc_poll_delay_ms(sc)));
	dev_info(&sc->client->dev, "VOOC handshake armed (DPDM->CP)\n");
	return 0;

fail:
	opd_sc8547_vooc_stop(sc);
	return ret;
}

/* Battery SOC as the power core reports it.  Every policy decision that
 * depends on SOC (the current ceiling, the high-SOC exit) has to use the same
 * number the vendor's charger votes with, not the stale copy that only gets
 * refreshed every tenth poll.
 */
static int opd_sc8547_vooc_read_soc(struct opd_sc8547 *sc)
{
	union power_supply_propval val = { 0 };

	if (!sc->vooc_batt_psy)
		sc->vooc_batt_psy = power_supply_get_by_name("mt6375-battery");
	if (!sc->vooc_batt_psy)
		return -ENODEV;
	if (power_supply_get_property(sc->vooc_batt_psy,
				      POWER_SUPPLY_PROP_CAPACITY, &val))
		return -EIO;
	sc->vooc_soc = val.intval;
	return 0;
}

/*
 * Coordinated high-SOC exit.
 *
 * The adapter gives up the boost on its own once the battery is nearly full:
 * measured 2026-12-14 it dropped the rail to ~2xVBAT with 20mA at 94-95% SOC
 * and then pulled VBUS to 0, which the USB controller reports as a detach and
 * re-enumerates.  Our side had no SOC policy, so the poll work kept the
 * session armed at a rail the adapter had already abandoned; the RX budget
 * collapsed to 5 s and the session was restarted, re-handed the DPDM to the
 * SoC and re-enumerated USB again - every few tens of seconds.
 *
 * Leaving first turns that teardown into one orderly handover: lower the
 * request so the adapter brings the rail down gently, then switch the pump
 * off, release the main charger and give the port back exactly once.  The
 * retired flag keeps every restart path (re-probe, stall, arm gate, attach)
 * from re-arming the boost for the rest of this plug-in.
 */
static void opd_sc8547_vooc_retire_tick(struct opd_sc8547 *sc)
{
	int soc;

	if (opd_vooc_exit_soc <= 0 || sc->vooc_retired)
		return;
	if (sc->vooc_grant_type != ADAPTER_TYPE_SVOOC)
		return;
	/* The cached copy only refreshes every tenth data update, which at a 1 ms
	 * poll is fast enough but at 20 ms is not; read it here, rate limited so
	 * the power supply mutex is not taken at poll rate.
	 */
	if (!sc->vooc_retire_ts ||
	    time_after_eq(jiffies, sc->vooc_retire_ts + msecs_to_jiffies(1000)) ||
	    !sc->vooc_retiring)
		opd_sc8547_vooc_read_soc(sc);
	soc = sc->vooc_soc;

	if (soc <= 0 || soc < opd_vooc_exit_soc)
		return;

	if (!sc->vooc_retiring) {
		sc->vooc_retiring = true;
		sc->vooc_retire_ts = jiffies;
		/* The rail is ours to bring down now, so the parked detector must
		 * not race us for it and release the main charger mid-slope.
		 */
		sc->vooc_parked = false;
		sc->vooc_idle_ts = 0;
		sc->cur_req = VOOC_CUR_MIN;
		sc->vooc_need_change_current = 1;
		dev_info(&sc->client->dev,
			 "vooc: SOC %d%% >= exit threshold %d%%, lowering the request to %dmA before handover\n",
			 soc, opd_vooc_exit_soc, VOOC_CUR_MIN * 100);
		return;
	}

	if (time_before(jiffies, sc->vooc_retire_ts +
			msecs_to_jiffies(VOOC_RETIRE_SETTLE_MS)))
		return;

	sc->vooc_retired = true;
	sc->vooc_retiring = false;
	dev_info(&sc->client->dev,
		 "vooc: retiring SVOOC at %d%% SOC (vbus=%dmV ichg=%dmA), main charger takes the port\n",
		 soc, sc->cp_vbus, sc->cp_ichg);
	opd_sc8547_vooc_stop(sc);
}

static void opd_sc8547_vooc_restart_session(struct opd_sc8547 *sc)
{
	int ret;

	/* A retired attach must not be re-armed: that is the whole point of the
	 * high-SOC exit, and the stall paths would undo it every few seconds.
	 */
	if (sc->vooc_retired || sc->vooc_denied)
		return;
	ret = opd_sc8547_vooc_start(sc);

	if (ret) {
		dev_err_ratelimited(&sc->client->dev, "vooc: restart failed: %d\n", ret);
		sc->vooc_restart_pending = true;
		mod_delayed_work(system_percpu_wq, &sc->vooc_work,
				 msecs_to_jiffies(100));
	}
}

/* A silent adapter must not let SC8547A's 1 s watchdog turn off a healthy
 * high-voltage pump before the bounded protocol timeout is evaluated.  Check
 * fresh status/ADC every 500 ms and feed the hardware only while switching,
 * battery voltage, and the SuperVOOC rail remain within the operating range.
 */
static void opd_sc8547_vooc_health_tick(struct opd_sc8547 *sc)
{
	unsigned long interval = msecs_to_jiffies(500);
	u8 wd;
	int ret;

	if (!sc->vooc_grant_type || !sc->vooc_main_suspended ||
	    !opd_vooc_auto_chg_en || (!sc->chg_en && !sc->chg_arm_pending))
		return;
	if (!time_after_eq(jiffies, sc->vooc_health_ts + interval))
		return;
	sc->vooc_health_ts = jiffies;

	ret = opd_sc8547_update_data(sc);
	if (ret) {
		dev_warn_ratelimited(&sc->client->dev,
				     "vooc: health telemetry failed (%d), resetting\n",
				     ret);
		opd_sc8547_vooc_reset_state(sc);
		return;
	}
	opd_sc8547_vooc_judge_arm(sc);
	if (!sc->chg_en)
		return;
	if (sc->cp_vbus < 6000 || sc->cp_vbus > VOOC_CHG_EN_MAX_MV ||
	    sc->cp_vbat < NORMAL_VBAT_MIN) {
		dev_warn_ratelimited(&sc->client->dev,
				     "vooc: unsafe pump telemetry vbus=%dmV vbat=%dmV, resetting\n",
				     sc->cp_vbus, sc->cp_vbat);
		opd_sc8547_vooc_reset_state(sc);
		return;
	}

	/* Fresh REG_07/REG_06 and ADC values confirm conversion. */
	sc->vooc_switch_ts = jiffies;
	if (!time_after_eq(jiffies,
			   sc->wd_ts + msecs_to_jiffies(500)))
		return;
	wd = sc->vooc_grant_type == ADAPTER_TYPE_SVOOC ?
		SC8547_WD_ROW : SC8547_VOOC_WD_ROW;
	ret = opd_sc8547_write_byte(sc, SC8547_REG_09, wd);
	if (ret) {
		dev_warn_ratelimited(&sc->client->dev,
				     "vooc: watchdog refresh failed (%d), resetting\n",
				     ret);
		opd_sc8547_vooc_reset_state(sc);
		return;
	}
	sc->wd_ts = jiffies;
}

static void opd_sc8547_vooc_poll(struct work_struct *work)
{
	struct opd_sc8547 *sc = container_of(to_delayed_work(work), struct opd_sc8547,
					    vooc_work);
	const char *stalled = NULL;

	guard(mutex)(&sc->vooc_lock);
	if (sc->suspended)
		return;
	if (sc->vooc_stop_pending) {
		bool restart = sc->vooc_restart_pending;
		int ret = opd_sc8547_vooc_stop(sc);

		sc->vooc_restart_pending = restart;
		if (ret || !restart)
			return;
	}
	if (sc->vooc_restart_pending) {
		opd_sc8547_vooc_restart_session(sc);
		return;
	}
	if (sc->vooc_vbus_gap_ts &&
	    time_after_eq(jiffies, sc->vooc_vbus_gap_ts +
			  msecs_to_jiffies(VOOC_PARK_GAP_MS))) {
		sc->vooc_vbus_gap_ts = 0;
		dev_info(&sc->client->dev,
			 "vooc: parked rail gone for %d ms, ending the session\n",
			 VOOC_PARK_GAP_MS);
		opd_sc8547_vooc_stop(sc);
		return;
	}
	if (!sc->vooc_negotiating)
		return;
	if (sc->vooc_main_suspended && !opd_vooc_auto_chg_en) {
		opd_sc8547_vooc_stop(sc);
		return;
	}

	/* Consume any waiting RX before checking deadlines. At high voltage
	 * GET_BATT_VOL or ASK_CURRENT can continue without IS_VUBS_OK.
	 * At low voltage repeated ASK_FASTCHG does not constitute progress.
	 */
	opd_sc8547_vooc_service(sc);
	if (sc->vooc_denied) {
		dev_info(&sc->client->dev,
			 "vooc: SuperVOOC refused by policy, stopping handshake for this attach\n");
		opd_sc8547_vooc_stop(sc);
		return;
	}
	if (!sc->vooc_negotiating)
		return;
	opd_sc8547_vooc_health_tick(sc);
	if (!sc->vooc_negotiating)
		return;
	opd_sc8547_vooc_retire_tick(sc);
	if (!sc->vooc_negotiating)
		return;
	/*
	 * Parked rail: the pump is enabled and still "switching" but moves no
	 * charge, and the adapter has stopped asking anything.  Nothing raises
	 * the rail (see the LOW verdict above), so the session is kept but the
	 * main charger gets the battery back: an empty pump with the charger
	 * suspended leaves the battery discharging (measured 2026-12-13).
	 */
	if (sc->chg_en && sc->vooc_grant_type == ADAPTER_TYPE_SVOOC &&
	    sc->cp_ichg < VOOC_CHG_MIN_MA &&
	    (sc->vooc_soc == 0 || sc->vooc_soc < 95)) {
		/*
		 * The adapter can lower VBUS while keeping the protocol exchange
		 * alive.  Restarting the session here disables the pump, changes the
		 * DPDM route and tears down USB, so it turns an adapter-side parked
		 * rail into a much larger disconnect.  Keep the session alive while
		 * the pump is still switching.  The independent health path remains
		 * responsible for unsafe VBUS, a dropped switching stage, I2C errors
		 * and watchdog failures.
		 */
		if (!sc->vooc_idle_ts) {
			sc->vooc_idle_ts = jiffies;
		} else if (time_after(jiffies, sc->vooc_idle_ts +
				      msecs_to_jiffies(VOOC_IDLE_WARN_MS))) {
			sc->vooc_idle_ts = jiffies;
			if (sc->vooc_idle_events < 0xffff)
				sc->vooc_idle_events++;
			dev_warn_ratelimited(&sc->client->dev,
				 "vooc: pump enabled but no charge current (vbus=%dmV vbat=%dmV ibus=%dmA int_flag=0x%02x reg06=0x%02x), holding session\n",
				 sc->cp_vbus, sc->cp_vbat, sc->cp_ichg,
				 sc->int_flag, sc->cp_status);
			/*
			 * Holding the rail with the main charger suspended is worse than
			 * restarting: measured 2026-12-13 the parked rail sat at 7.6 V with
			 * 18 mA while MT6375 stayed suspended and the battery reported a
			 * -2 mA drain (mt6375-battery current_now is microamps).  Release
			 * the main charger instead so charging continues
			 * from the parked rail, and stop re-arming the pump onto a rail the
			 * adapter has already given up on until it talks again.
			 */
			if (!sc->vooc_parked) {
				int off = opd_sc8547_vooc_disable_pump(sc);

				if (off) {
					dev_err_ratelimited(&sc->client->dev,
						"vooc: park handover failed (%d), stopping session\n",
						off);
					opd_sc8547_vooc_stop(sc);
					return;
				}
				sc->vooc_parked = true;
				sc->vooc_park_ts = jiffies;
			}
		}
	} else {
		sc->vooc_idle_ts = 0;
		/*
		 * Only a frame that arrived after we parked means the adapter took
		 * the rail back.  The main charger we just released also pushes
		 * cp_ichg past VOOC_CHG_MIN_MA and the rail above 2*VBAT, which used
		 * to un-park us here and hand the 5 s stall timer straight back.
		 */
		if (sc->vooc_parked &&
		    time_after_eq(sc->vooc_last_frame_ts, sc->vooc_park_ts))
			sc->vooc_parked = false;
	}
	/* Silence alone is not a fault while the pump keeps converting: the
	 * adapter stops sending GET_BATT_VOL once it accepts the requested rail
	 * (measured 2026-12-13: `rx=0x41 move=1` answered, then exactly 5 s of
	 * no RX at 8.38 V with reg06=0x04 and 0.7-0.76 A on every sample).
	 * Restart only on proven pump inactivity, or on silence whose whole
	 * span also had no confirmed conversion.
	 */
	/* Only a SVOOC grant expects the pump to convert; VOOC 2.0/3.0 stay at
	 * 5 V on the main charger, so "no conversion" is their normal state and
	 * must not restart the session every 5 s (measured 2026-12-13).
	 */
	if (sc->vooc_grant_type == ADAPTER_TYPE_SVOOC && !sc->vooc_parked &&
	    !sc->vooc_vbus_gap_ts && !sc->vooc_retired &&
	    time_after_eq(jiffies, sc->vooc_switch_ts +
			  msecs_to_jiffies(VOOC_SWITCH_TIMEOUT_MS)))
		stalled = sc->vooc_main_suspended ? "pump not switching" : "pump idle";
	/* A converting pump on a high rail survives a long adapter silence; the
	 * rail, ADC and watchdog checks above still guard it every 500 ms.  The
	 * bound is what makes the silence finite: past it the session is re-armed
	 * even though the pump still converts, because the adapter is then the
	 * part nobody can vouch for.
	 */
	/* A parked rail is an intentional adapter-idle state. Do not turn
	 * its silence into a pump restart; health checks still run above, and
	 * a new frame or USB detach drives the next state transition.
	 */
	else if (!sc->vooc_parked && !sc->vooc_vbus_gap_ts && !sc->vooc_retired &&
		 sc->cp_vbus >= 6000 &&
		 time_after_eq(jiffies, sc->vooc_last_frame_ts +
			       msecs_to_jiffies(sc->chg_en ? VOOC_RX_HEALTHY_MS :
						VOOC_RX_TIMEOUT_MS)))
		stalled = "RX timeout";
	/* The low-voltage recovery for a stuck negotiation.  A pump that is
	 * already converting is not stuck: it keeps the rail up with no traffic,
	 * and the 500 ms health tick above is what guards it then.
	 */
	/* A direct-mode grant has no periodic traffic to make progress with:
	 * VOOC 2.0/3.0 stop talking once the adapter accepts the current and the
	 * main charger carries it.  Treating that silence as a stall restarted
	 * the session every 5 s (measured 2026-12-13: `protocol stalled at
	 * 5025mV phase=0x04 model=0x6c`, then the whole curve was replayed four
	 * times in two seconds) and kept the adapter from ever offering more.
	 */
	else if (!sc->chg_en && !sc->vooc_parked && !sc->vooc_vbus_gap_ts &&
		 !sc->vooc_retired &&
		 sc->vooc_grant_type != ADAPTER_TYPE_VOOC30 &&
		 sc->vooc_grant_type != ADAPTER_TYPE_VOOC20 &&
		 time_after_eq(jiffies, sc->vooc_progress_ts + msecs_to_jiffies(5000))) {
		stalled = "protocol stalled";
	}
	if (stalled) {
		dev_warn(&sc->client->dev,
			 "vooc: %s at %dmV phase=0x%02x model=0x%02x curve=%u restarts=%u\n",
			 stalled, sc->cp_vbus, sc->vooc_ask_cmd, sc->vooc_model_ver,
			 sc->vooc_batt_sys, sc->boost_restarts);
		if (sc->boost_restarts >= 40) {
			opd_sc8547_vooc_stop(sc);
			return;
		}
		sc->boost_restarts++;
		opd_sc8547_vooc_restart_session(sc);
		return;
	}
	/* A silent but switching session must keep its session budget once the
	 * adapter comes back, not inherit an old stall count.
	 */
	if (sc->cp_vbus >= 6000 && sc->chg_en)
		sc->boost_restarts = 0;
	mod_delayed_work(system_percpu_wq, &sc->vooc_work,
			 msecs_to_jiffies(opd_sc8547_vooc_poll_delay_ms(sc)));
}

/* Read the protocol-engine interrupt flags (0x41/0x42/0x43) and update the
 * handshake state.  INT_FLAG2 bit6 = success, bit7 = fail.
 */
static int opd_sc8547_poll_handshake(struct opd_sc8547 *sc, u8 *flags)
{
	u8 buf[SC8547A_FLAG_NUM];
	int ret;

	ret = opd_sc8547_read_block(sc, SC8547A_ADDR_INT_FLAG1, buf,
				    SC8547A_FLAG_NUM);
	if (ret < 0)
		return ret;
	if (flags) {
		flags[0] = buf[0];
		flags[1] = buf[1];
		flags[2] = buf[2];
	}
	sc->int_flag = buf[1];
	if (buf[1] & SC8547A_FLAG_HANDSHAKE_SUCCESS)
		sc->hs_state = HS_SUCCESS;
	else if (buf[1] & SC8547A_FLAG_HANDSHAKE_FAIL)
		sc->hs_state = HS_FAIL;
	return 0;
}

/* ------------------------------------------------------------------ */
/* debugfs: registers dump/write, mode select, telemetry             */
/* ------------------------------------------------------------------ */

static int opd_sc8547_dbg_registers_show(struct seq_file *s, void *v)
{
	struct opd_sc8547 *sc = s->private;
	u8 addr, val;
	int ret;

	guard(mutex)(&sc->vooc_lock);
	if (sc->suspended)
		return -EBUSY;
	for (addr = 0x00; addr <= 0x3c; addr++) {
		/* skip protocol-engine window + a few reserved */
		if (addr >= 0x24 && addr <= 0x2a)
			continue;
		if (addr >= 0x2d && addr <= 0x32)
			continue;
		ret = opd_sc8547_read_byte(sc, addr, &val);
		if (ret >= 0)
			seq_printf(s, "reg[0x%02x] = 0x%02x\n", addr, val);
	}
	return 0;
}
static int opd_sc8547_dbg_reg_open(struct inode *inode, struct file *file)
{
	return single_open(file, opd_sc8547_dbg_registers_show,
			   inode->i_private);
}

static ssize_t opd_sc8547_dbg_registers_write(struct file *f,
					  const char __user *buf,
					  size_t count, loff_t *ppos)
{
	struct opd_sc8547 *sc = ((struct seq_file *)f->private_data)->private;
	char kbuf[32];
	unsigned int reg, val;
	int n;

	if (count >= sizeof(kbuf))
		count = sizeof(kbuf) - 1;
	if (copy_from_user(kbuf, buf, count))
		return -EFAULT;
	kbuf[count] = '\0';
	n = sscanf(kbuf, "%x %x", &reg, &val);
	if (n != 2 || reg > 0xff)
		return -EINVAL;
	guard(mutex)(&sc->vooc_lock);
	if (sc->suspended || sc->vooc_negotiating || sc->vooc_stop_pending)
		return -EBUSY;
	return opd_sc8547_write_byte(sc, (u8)reg, (u8)val) ?: count;
}

static const struct file_operations opd_sc8547_dbg_reg_fops = {
	.owner		= THIS_MODULE,
	.open		= opd_sc8547_dbg_reg_open,
	.read		= seq_read,
	.write		= opd_sc8547_dbg_registers_write,
	.llseek		= seq_lseek,
	.release	= single_release,
};

static ssize_t opd_sc8547_dbg_mode_write(struct file *f, const char __user *buf,
				     size_t count, loff_t *ppos)
{
	struct opd_sc8547 *sc = f->private_data;
	char kbuf[16];
	int n;

	if (count >= sizeof(kbuf))
		count = sizeof(kbuf) - 1;
	if (copy_from_user(kbuf, buf, count))
		return -EFAULT;
	kbuf[count] = '\0';

	guard(mutex)(&sc->vooc_lock);
	if (sc->suspended || sc->vooc_negotiating || sc->vooc_stop_pending)
		return -EBUSY;
	if (!strncmp(kbuf, "svooc", 5))
		n = opd_sc8547_hw_setting(sc, MODE_SVOOC);
	else if (!strncmp(kbuf, "vooc", 4))
		n = opd_sc8547_hw_setting(sc, MODE_VOOC);
	else if (!strncmp(kbuf, "5v2a", 4))
		n = opd_sc8547_hw_setting(sc, MODE_5V2A);
	else if (!strncmp(kbuf, "pdqc", 4))
		n = opd_sc8547_hw_setting(sc, MODE_PDQC);
	else if (!strncmp(kbuf, "init", 4))
		n = opd_sc8547_hw_setting(sc, MODE_INIT);
	else if (!strncmp(kbuf, "reset", 5))
		n = opd_sc8547_hw_setting(sc, MODE_RESET);
	else if (!strncmp(kbuf, "reactive", 8))
		n = opd_sc8547_hw_setting(sc, MODE_REACTIVE);
	else
		return -EINVAL;

	return n ?: count;
}

static int opd_sc8547_dbg_mode_open(struct inode *inode, struct file *file)
{
	file->private_data = inode->i_private;
	return 0;
}

/* debugfs "regwrite": raw single-byte register poke, "<reg> <val>" in hex.
 * Needed to map the SC8547A's undocumented BUS_OVP trip point for 11V input.
 */
static ssize_t opd_sc8547_dbg_regwrite_write(struct file *f,
					     const char __user *buf,
					     size_t count, loff_t *ppos)
{
	struct opd_sc8547 *sc = f->private_data;
	char kbuf[32];
	unsigned int reg, val;

	if (count >= sizeof(kbuf))
		count = sizeof(kbuf) - 1;
	if (copy_from_user(kbuf, buf, count))
		return -EFAULT;
	kbuf[count] = '\0';
	if (sscanf(kbuf, "%x %x", &reg, &val) != 2)
		return -EINVAL;
	if (reg > 0x3f || val > 0xff)
		return -EINVAL;
	guard(mutex)(&sc->vooc_lock);
	if (sc->suspended || sc->vooc_negotiating || sc->vooc_stop_pending)
		return -EBUSY;
	if (opd_sc8547_write_byte(sc, (u8)reg, (u8)val) < 0)
		return -EIO;
	return count;
}

static const struct file_operations opd_sc8547_dbg_regwrite_fops = {
	.owner		= THIS_MODULE,
	.open		= opd_sc8547_dbg_mode_open,
	.write		= opd_sc8547_dbg_regwrite_write,
};

static const struct file_operations opd_sc8547_dbg_mode_fops = {
	.owner		= THIS_MODULE,
	.open		= opd_sc8547_dbg_mode_open,
	.write		= opd_sc8547_dbg_mode_write,
};

static int opd_sc8547_dbg_telemetry_show(struct seq_file *s, void *v)
{
	struct opd_sc8547 *sc = s->private;

	guard(mutex)(&sc->vooc_lock);
	if (sc->suspended)
		return -EBUSY;
	if (opd_sc8547_update_data(sc))
		return -EIO;
	seq_printf(s, "ichg   = %d\n", sc->cp_ichg);
	seq_printf(s, "vbus   = %d\n", sc->cp_vbus);
	seq_printf(s, "vbat   = %d\n", sc->cp_vbat);
	seq_printf(s, "vsys   = %d\n", sc->cp_vsys);
	seq_printf(s, "vac    = %d\n", sc->cp_vac);
	seq_printf(s, "int_flag = 0x%02x\n", sc->int_flag);
	return 0;
}
static int opd_sc8547_dbg_tel_open(struct inode *inode, struct file *file)
{
	return single_open(file, opd_sc8547_dbg_telemetry_show,
			   inode->i_private);
}

static const struct file_operations opd_sc8547_dbg_telemetry_fops = {
	.owner		= THIS_MODULE,
	.open		= opd_sc8547_dbg_tel_open,
	.read		= seq_read,
	.llseek		= seq_lseek,
	.release	= single_release,
};

/* ------------------------------------------------------------------ */
/* debugfs: vooc handshake control (Phase 3)                          */
/* ------------------------------------------------------------------ */

static ssize_t opd_sc8547_dbg_vooc_write(struct file *f,
					 const char __user *buf,
					 size_t count, loff_t *ppos)
{
	struct opd_sc8547 *sc = ((struct seq_file *)f->private_data)->private;
	char kbuf[16];
	int ret;

	if (count >= sizeof(kbuf))
		count = sizeof(kbuf) - 1;
	if (copy_from_user(kbuf, buf, count))
		return -EFAULT;
	kbuf[count] = '\0';

	guard(mutex)(&sc->vooc_lock);
	if (sc->suspended)
		return -EBUSY;
	if (!strncmp(kbuf, "start", 5)) {
		sc->boost_restarts = 0;
		sc->vooc_denied = false;
		ret = opd_sc8547_vooc_start(sc);
		return ret ? ret : (ssize_t)count;
	}
	if (!strncmp(kbuf, "stop", 4)) {
		ret = opd_sc8547_vooc_stop(sc);
		return ret ? ret : (ssize_t)count;
	}
	if (!strncmp(kbuf, "chg_on", 6)) {
		u8 r07 = 0, r06 = 0;

		if (sc->vooc_negotiating || sc->vooc_stop_pending)
			return -EBUSY;
		ret = opd_sc8547_pump_start(sc, &r07, &r06);
		if (ret)
			return ret;
		if (!(r07 & SC8547_CHG_EN))
			return -EIO;
		if (!(r06 & SC8547_CP_SWITCHING_STAT))
			return -EAGAIN;
		sc->chg_en = true;
		return (ssize_t)count;
	}
	if (!strncmp(kbuf, "chg_off", 6)) {
		ret = opd_sc8547_vooc_stop(sc);
		return ret ? ret : (ssize_t)count;
	}
	/* vac_ok: the precondition on its own, for a manual REG_07 poke */
	if (!strncmp(kbuf, "vac_ok", 6)) {
		if (sc->vooc_negotiating || sc->vooc_stop_pending)
			return -EBUSY;
		ret = opd_sc8547_force_vac_ok(sc);
		return ret ? ret : (ssize_t)count;
	}

	return -EINVAL;
}

static int opd_sc8547_dbg_vooc_show(struct seq_file *s, void *v)
{
	struct opd_sc8547 *sc = s->private;
	u8 flags[SC8547A_FLAG_NUM] = { 0 };
	static const char *const hs_names[] = {
		[HS_IDLE]	= "idle",
		[HS_WAIT]	= "wait",
		[HS_SUCCESS]	= "success",
		[HS_FAIL]	= "fail",
	};
	const char *hs;

	guard(mutex)(&sc->vooc_lock);
	if (sc->suspended)
		return -EBUSY;
	/* refresh telemetry and, while armed, the handshake flags */
	if (opd_sc8547_update_data(sc))
		return -EIO;
	if (sc->protocol_on)
		opd_sc8547_poll_handshake(sc, flags);

	if (sc->hs_state >= HS_IDLE && sc->hs_state <= HS_FAIL)
		hs = hs_names[sc->hs_state];
	else
		hs = "?";

	seq_printf(s, "state=%s protocol_on=%d\n", hs, sc->protocol_on);
	seq_printf(s, "dpdm switch1=%d ctrl=%d\n",
		   sc->dpdm_switch1 ?
			gpiod_get_value_cansleep(sc->dpdm_switch1) : -1,
		   sc->switch_ctrl ?
			gpiod_get_value_cansleep(sc->switch_ctrl) : -1);
	seq_printf(s, "int_flag1=0x%02x int_flag2=0x%02x int_flag3=0x%02x\n",
		   flags[0], flags[1], flags[2]);
	seq_printf(s, "cp_int_flag(0x0f)=0x%02x adapter_info=0x%04x chg_en=%d\n",
		   sc->int_flag, sc->adapter_info, sc->chg_en);
	seq_printf(s, "adapter_type=%u head=0x%02x move=%d cmd=0x%02x next=0x%02x\n",
		   sc->vooc_adapter_type, sc->vooc_head, sc->vooc_move_head,
		   sc->vooc_adapter_mesg, sc->vooc_next_cmd);
	seq_printf(s, "probe=%d count=%u allow=%d vol_again=%d vbus_st=%u gate=%u ign=%u txfail=%u txdone=%u irq=%u seq=%u\n",
		   sc->vooc_ask_vooc3_detect, sc->vooc_detect_count,
		   sc->vooc_fastchg_allow, sc->vooc_ask_vol_again,
		   sc->vooc_vbus_status, sc->vooc_start_valid_frame,
		   sc->vooc_ignore_count, sc->vooc_tx_fail_count,
		   sc->vooc_tx_done_count, sc->vooc_irq_count,
		   sc->vooc_seq_mismatch);
	seq_printf(s, "adv=%u\n", sc->vooc_adv_count);
	seq_printf(s, "grant_type=%u main_suspended=%d stop_pending=%d restarts=%u\n",
		   sc->vooc_grant_type, sc->vooc_main_suspended,
		   sc->vooc_stop_pending, sc->boost_restarts);
	seq_printf(s, "soc=%d%% exit_soc=%d retire retiring=%d retired=%d parked=%d denied=%d\n",
		   sc->vooc_soc, opd_vooc_exit_soc, sc->vooc_retiring,
		   sc->vooc_retired, sc->vooc_parked, sc->vooc_denied);
	seq_printf(s, "cur loop=%d req=%u steps=%u vbus_max=%dmV ichg=%dmA\n",
		   sc->cur_loop_active, sc->cur_req, sc->cur_steps,
		   sc->cur_vbus_max, sc->cp_ichg);
	seq_printf(s, "id: rand_start=%d ask_cnt=%u check_cnt=%u ok=%d local=0x%03x far=0x%03x rand=0x%02x/0x%02x ask_cmd=0x%02x\n",
		   sc->vooc_rand_start, sc->vooc_ask_check_count,
		   sc->vooc_check_count, sc->vooc_check_ok, sc->vooc_code_local,
		   sc->vooc_code_far, sc->vooc_rand_l, sc->vooc_rand_h,
		   sc->vooc_ask_cmd);
	seq_printf(s, "vbus=%umV vbat=%umV vsys=%umV ichg=%umA vac=%umV\n",
		   sc->cp_vbus, sc->cp_vbat, sc->cp_vsys, sc->cp_ichg,
		   sc->cp_vac);
	return 0;
}

static int opd_sc8547_dbg_vooc_open(struct inode *inode, struct file *file)
{
	return single_open(file, opd_sc8547_dbg_vooc_show, inode->i_private);
}

static const struct file_operations opd_sc8547_dbg_vooc_fops = {
	.owner		= THIS_MODULE,
	.open		= opd_sc8547_dbg_vooc_open,
	.read		= seq_read,
	.write		= opd_sc8547_dbg_vooc_write,
	.llseek		= seq_lseek,
	.release	= single_release,
};

/* ------------------------------------------------------------------ */
/* probe / remove                                                     */
/* ------------------------------------------------------------------ */

static bool opd_sc8547_hw_version_check(struct opd_sc8547 *sc)
{
	u8 val = 0;

	if (opd_sc8547_read_byte(sc, SC8547_REG_36, &val))
		return false;
	return val == SC8547A_DEVICE_ID;
}

static int opd_sc8547_probe(struct i2c_client *client)
{
	struct device_node *node = client->dev.of_node;
	struct opd_sc8547 *sc;

	sc = devm_kzalloc(&client->dev, sizeof(*sc), GFP_KERNEL);
	if (!sc)
		return -ENOMEM;

	sc->client = client;
	mutex_init(&sc->lock);
	mutex_init(&sc->vooc_lock);
	INIT_DELAYED_WORK(&sc->vooc_work, opd_sc8547_vooc_poll);
	sc->vooc_ask_check_count = ADAPTER_ASK_CHECK_COUNT;
	sc->vooc_next_cmd = VOOC_CMD_ASK_FASTCHG_ORNOT;
	i2c_set_clientdata(client, sc);

	/* Phase 3: DPDM routing GPIOs (optional; absent = no mux control) */
	sc->dpdm_switch1 = devm_gpiod_get_optional(&client->dev, "dpdm-switch",
						   GPIOD_OUT_LOW);
	if (IS_ERR(sc->dpdm_switch1))
		return dev_err_probe(&client->dev, PTR_ERR(sc->dpdm_switch1),
				     "dpdm-switch-gpios\n");
	sc->switch_ctrl = devm_gpiod_get_optional(&client->dev, "switch-ctrl",
						  GPIOD_OUT_LOW);
	if (IS_ERR(sc->switch_ctrl))
		return dev_err_probe(&client->dev, PTR_ERR(sc->switch_ctrl),
				     "switch-ctrl-gpios\n");

	sc->ocp_reg = SC8547_DEFAULT_OCP_REG;
	sc->ovp_reg = SC8547_DEFAULT_OVP_REG;
	if (node) {
		of_property_read_u32(node, "ocp_reg", &sc->ocp_reg);
		of_property_read_u32(node, "ovp_reg", &sc->ovp_reg);
	}
	dev_info(&client->dev, "ocp_reg=0x%02x ovp_reg=0x%02x\n",
		 sc->ocp_reg, sc->ovp_reg);

	if (!i2c_check_functionality(client->adapter,
				     I2C_FUNC_SMBUS_BYTE_DATA |
				     I2C_FUNC_SMBUS_WORD_DATA |
				     I2C_FUNC_SMBUS_I2C_BLOCK))
		return -EIO;

	if (!opd_sc8547_hw_version_check(sc)) {
		dev_err(&client->dev,
			"device ID mismatch (reg 0x36 != 0x%02x)\n",
			SC8547A_DEVICE_ID);
		return -ENODEV;
	}

	/*
	 * The adapter wants the reply inside a sub-millisecond slot after the
	 * frame finishes: measured 2026-12-11, a poll loop lands only about one
	 * reply in ten, at 3 ms and at 1 ms alike.  The pump's INTB is wired
	 * (vendor DT: EINT9, GPIO40), so take the frame from the interrupt and
	 * leave the poll as a slow safety net.
	 */
	sc->irq = client->irq;
	if (sc->irq <= 0)
		sc->irq = opd_sc8547_vooc_map_irq();
	if (sc->irq > 0) {
		int irq_ret;

		irq_ret = devm_request_threaded_irq(&client->dev, sc->irq, NULL,
						   opd_sc8547_vooc_irq,
						   IRQF_ONESHOT | IRQF_TRIGGER_FALLING,
						   "sc8547a-vooc", sc);
		if (irq_ret) {
			dev_warn(&client->dev,
				 "vooc irq %d unavailable (%d), polling only\n",
				 sc->irq, irq_ret);
			sc->irq = 0;
		} else {
			dev_info(&client->dev, "vooc irq %d registered\n",
				 sc->irq);
		}
	}

	sc->dbg_dir = debugfs_create_dir(dev_name(&client->dev), NULL);
	debugfs_create_file("registers", 0600, sc->dbg_dir, sc,
			    &opd_sc8547_dbg_reg_fops);
	debugfs_create_file("mode", 0200, sc->dbg_dir, sc,
			    &opd_sc8547_dbg_mode_fops);
	debugfs_create_file("telemetry", 0400, sc->dbg_dir, sc,
			    &opd_sc8547_dbg_telemetry_fops);
	debugfs_create_file("vooc", 0600, sc->dbg_dir, sc,
			    &opd_sc8547_dbg_vooc_fops);
	debugfs_create_file("regwrite", 0200, sc->dbg_dir, sc,
			    &opd_sc8547_dbg_regwrite_fops);

	/* Auto-arm on plug-in: without this a session can only be started by
	 * hand within a second of the plug, which made every measurement
	 * unrepeatable (see opd_sc8547_vbus_notify()).
	 */
	sc->usb_psy = power_supply_get_by_name("mt6375-usb");
	if (sc->usb_psy) {
		sc->vbus_nb.notifier_call = opd_sc8547_vbus_notify;
		if (!power_supply_reg_notifier(&sc->vbus_nb)) {
			sc->vbus_nb_registered = true;
			/* Sample after registration to cover a cable already present. */
			opd_sc8547_vbus_notify(&sc->vbus_nb, PSY_EVENT_PROP_CHANGED,
						 sc->usb_psy);
		}
	} else {
		dev_warn(&client->dev, "mt6375-usb not found, plug-in auto-arm disabled\n");
	}

	dev_info(&client->dev,
		 "SC8547A probed (VOOC PHY and charge pump)\n");
	return 0;
}

static int opd_sc8547_quiesce(struct opd_sc8547 *sc)
{
	int ret = 0;

	mutex_lock(&sc->vooc_lock);
	sc->suspended = true;
	sc->vooc_restart_pending = false;
	if (sc->protocol_on || sc->vooc_stop_pending || sc->vooc_main_suspended ||
	    sc->chg_en || sc->chg_arm_pending || sc->cp_seq_done)
		ret = opd_sc8547_vooc_stop(sc);
	mutex_unlock(&sc->vooc_lock);
	/* A running callback may itself be waiting on vooc_lock. */
	cancel_delayed_work_sync(&sc->vooc_work);
	return ret;
}

static void opd_sc8547_remove(struct i2c_client *client)
{
	struct opd_sc8547 *sc = i2c_get_clientdata(client);

	if (sc->vbus_nb_registered)
		power_supply_unreg_notifier(&sc->vbus_nb);
	debugfs_remove_recursive(sc->dbg_dir);
	if (opd_sc8547_quiesce(sc) && opd_sc8547_quiesce(sc))
		dev_err(&client->dev,
			"vooc: shutdown incomplete during removal, leaving main charger suspended\n");
	if (sc->vooc_batt_psy)
		power_supply_put(sc->vooc_batt_psy);
	if (sc->usb_psy)
		power_supply_put(sc->usb_psy);
}

static void opd_sc8547_shutdown(struct i2c_client *client)
{
	struct opd_sc8547 *sc = i2c_get_clientdata(client);

	if (!sc)
		return;
	if (opd_sc8547_quiesce(sc))
		dev_err(&client->dev,
			"vooc: shutdown incomplete, leaving main charger suspended\n");
}

static const struct of_device_id opd_sc8547_of_match[] = {
	{ .compatible = "oplus,sc8547a" },
	{ }
};
MODULE_DEVICE_TABLE(of, opd_sc8547_of_match);

/*
 * The negotiation worker polls REG_2E every 3-20 ms and the INTB handler can do
 * the same from interrupt context.  Neither is stopped by a system sleep on its
 * own: on 2026-12-12 the poll fired while i2c-16 was already suspended and the
 * core answered with "Transfer while suspended" plus ten -ESHUTDOWN reads.  Drop
 * the handshake and quiesce the worker before the adapter goes down, and never
 * arm a new session from the resume path (the adapter is gone or was re-plugged).
 */
static int opd_sc8547_pm_suspend(struct device *dev)
{
	struct opd_sc8547 *sc = i2c_get_clientdata(to_i2c_client(dev));
	int ret = opd_sc8547_quiesce(sc);

	if (ret) {
		/* PM does not call resume on the device that vetoes suspend. */
		guard(mutex)(&sc->vooc_lock);
		sc->suspended = false;
		mod_delayed_work(system_percpu_wq, &sc->vooc_work,
				 msecs_to_jiffies(100));
	}
	return ret;
}

static int opd_sc8547_pm_resume(struct device *dev)
{
	struct opd_sc8547 *sc = i2c_get_clientdata(to_i2c_client(dev));

	guard(mutex)(&sc->vooc_lock);
	sc->suspended = false;
	return 0;
}

static DEFINE_SIMPLE_DEV_PM_OPS(opd_sc8547_pm_ops, opd_sc8547_pm_suspend,
				opd_sc8547_pm_resume);

static const struct i2c_device_id opd_sc8547_id[] = {
	{ "oplus,sc8547a", 0 },
	{ }
};
MODULE_DEVICE_TABLE(i2c, opd_sc8547_id);

static struct i2c_driver opd_sc8547_driver = {
	.driver = {
		.name		= "opd-sc8547a",
		.of_match_table	= opd_sc8547_of_match,
		.pm		= &opd_sc8547_pm_ops,
	},
	.probe		= opd_sc8547_probe,
	.remove		= opd_sc8547_remove,
	.shutdown	= opd_sc8547_shutdown,
	.id_table	= opd_sc8547_id,
};

module_i2c_driver(opd_sc8547_driver);

MODULE_DESCRIPTION("SC SC8547A charge-pump / VOOC-PHY register driver (OPD2407)");
MODULE_LICENSE("GPL");
