// SPDX-License-Identifier: GPL-2.0
/*
 * opd-sc8547a - SC8547A charge-pump / VOOC-PHY register driver for OPD2407
 *
 * Phase 2 of the SuperVOOC bring-up (see supervooc-实现方案.md).  The SC8547A
 * is a UFCS/VOOC protocol engine + 2:1 charge pump on i2c12 (@11cc2000) at
 * 0x6F.  D+/D- messaging is done by the chip hardware; the AP only pokes I2C
 * registers.  This driver is the register layer ported from the vendor
 * oplus_sc8547a.c with the oplus framework (voocphy_manager / ops table /
 * chglib / mms_wired) stripped out.
 *
 * Scope (Phase 2): I2C byte/word/block access, the SVOOC/VOOC/5V2A/PDQC mode
 * register tables, init/reset/teardown sequences, charge-pump telemetry, and a
 * debugfs interface to set a mode and dump registers.  Handshake state machine,
 * DPDM routing (GPIO115/134) and power_supply integration come in Phase 3/4.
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
/* REG_07 */
#define SC8547_CHG_EN		BIT(7)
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
	struct mutex lock;	/* serialises all I2C access */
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
	u16 adapter_info;	/* REG_2E/2F RX word from charger (negotiation) */
	bool chg_en;		/* REG_07 bit7 charge-pump enable state */
	/* Phase 3: DPDM routing (GPIO115/134) + VOOC handshake */
	struct gpio_desc *dpdm_switch1;	/* GPIO115 D+/D- mux to CP */
	struct gpio_desc *switch_ctrl;	/* GPIO134 companion switch */
	int hs_state;			/* enum opd_sc8547_hs */
	bool protocol_on;		/* VOOC handshake armed */
	/* Phase 4: VOOC negotiation state machine (adapter command loop) */
	struct delayed_work vooc_work;	/* polls REG_2E for adapter frames */
	u8 vooc_tx_buff[2];		/* TX frame: tx[0] bits3-7, tx[1] bits0-1 */
	u8 vooc_adapter_type;		/* ADAPTER_TYPE_* */
	u8 vooc_head;			/* inverted frame head stamped on TX */
	bool vooc_move_head;		/* move-head frame variant */
	u8 vooc_adapter_mesg;		/* last adapter command received */
	u8 vooc_next_cmd;		/* expected next adapter command */
	u8 vooc_vbus_status;		/* VOOC_VBUS_LOW/NORMAL/HIGH */
	u8 vooc_last_rx;		/* last RX data byte (de-dup) */
	u8 vooc_current_expect;		/* requested charge-current code */
	bool vooc_fastchg_allow;	/* answer ASK_FASTCHG_ORNOT with allow */
	bool vooc_negotiating;		/* state machine armed */
	/* r8: vendor-faithful negotiation state (oplus_ap_voocphy.c) */
	u8 vooc_detect_count;		/* adapter_model_detect_count (VOOC3 probe) */
	bool vooc_ask_vooc3_detect;	/* VOOC3-vs-VOOC2 probe armed */
	bool vooc_ask_vol_again;	/* high-SOC GET_BATT_VOL first reply sent */
	u8 vooc_head_err_count;		/* unknown-head error counter */
	u8 vooc_vbatt_err_count;	/* vbus/vbatt sanity error counter */
	bool vooc_start_valid_frame;	/* FIRST_FRAME (0xa8) gate passed */
	u8 vooc_ignore_count;		/* ignored abnormal first frames */
	u32 vooc_tx_fail_count;		/* TXDATA_WR_FAIL occurrences */
	u32 vooc_adv_count;		/* frames that moved past ASK_FASTCHG */
	u32 vooc_seq_mismatch;		/* out-of-sequence adapter frames seen */
	u8 vooc_vooc30_frames;		/* VOOC3-head ASK_FASTCHG count */
	/* battery state for the SOC-dependent current request */
	struct power_supply *vooc_batt_psy;
	int vooc_soc;			/* last known SOC%, <=0 unknown */
	u8 vooc_soc_div;
	/* SVOOC/VOOC30 identification handshake */
	u8 vooc_rand_l;			/* 7-bit nonce, low half */
	u8 vooc_rand_h;			/* 7-bit nonce, high half */
	u16 vooc_code_local;		/* (h << 9) | (l << 1) */
	u8 vooc_code_present_l;		/* current code nibble pair to send */
	u8 vooc_code_present_h;
	u8 vooc_code_next_l;		/* next-round code */
	u8 vooc_code_next_h;
	u16 vooc_code_far;		/* code echoed back by the adapter */
	u8 vooc_check_count;		/* adapter_check_cmmu_count */
	u8 vooc_ask_check_count;	/* identification retries left */
	bool vooc_check_ok;		/* adapter identity verified */
	bool vooc_allow_ready;		/* full model/curve pass done -> allow ok */
	bool vooc_batt_sys_finished;	/* ask_bat_model exchange completed */
	bool vooc_rand_start;		/* identification armed by ASK_FASTCHG */
	u8 vooc_ask_cmd;		/* sticky request dispatcher (0xF1 phase) */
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
	opd_sc8547_i2c_error(sc, ret < 0);
	mutex_unlock(&sc->lock);
	return ret;
}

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
				     enable ? SC8547_CHG_EN : 0x00);
}

static int opd_sc8547_get_chg_enable(struct opd_sc8547 *sc, u8 *data)
{
	int ret = opd_sc8547_read_byte(sc, SC8547_REG_07, data);

	if (!ret && data)
		*data >>= 7;
	return ret;
}

static int opd_sc8547_set_adc_enable(struct opd_sc8547 *sc, bool enable)
{
	return opd_sc8547_write_byte(sc, SC8547_REG_11,
				     enable ? SC8547_ADC_EN : 0x00);
}

static void opd_sc8547_send_handshake(struct opd_sc8547 *sc)
{
	opd_sc8547_write_byte(sc, SC8547_REG_2B, 0x81);
}

static int opd_sc8547_set_sstimeout_ucp(struct opd_sc8547 *sc, bool enable)
{
	u8 reg_data;
	int ret;

	ret = opd_sc8547_read_byte(sc, SC8547_REG_05, &reg_data);
	if (ret)
		return ret;
	if (enable) {
		ret = opd_sc8547_update_bits(sc, SC8547_REG_05,
					     SC8547_IBUS_UCP_DIS_MASK, 0);
		ret |= opd_sc8547_update_bits(sc, SC8547_REG_08,
					      SC8547_SS_TIMEOUT_SET_MASK,
					      SC8547_SS_TIMEOUT_81920MS <<
					      SC8547_SS_TIMEOUT_SET_SHIFT);
	} else {
		ret = opd_sc8547_update_bits(sc, SC8547_REG_05,
					     SC8547_IBUS_UCP_DIS_MASK,
					     SC8547_IBUS_UCP_DIS_MASK);
		ret |= opd_sc8547_update_bits(sc, SC8547_REG_08,
					      SC8547_SS_TIMEOUT_SET_MASK,
					      SC8547_SS_TIMEOUT_DISABLE <<
					      SC8547_SS_TIMEOUT_SET_SHIFT);
	}
	return ret;
}

/* ------------------------------------------------------------------ */
/* telemetry                                                           */
/* ------------------------------------------------------------------ */

static int opd_sc8547_get_cp_ichg(struct opd_sc8547 *sc)
{
	u8 blk[2] = { 0 };
	int ret;

	ret = opd_sc8547_read_block(sc, SC8547_REG_13, blk, 2);
	if (ret < 0)
		return ret;
	return ((blk[0] << 8) | blk[1]) * SC8547_IBUS_ADC_LSB;
}

static int opd_sc8547_get_cp_vbus(struct opd_sc8547 *sc)
{
	u8 blk[2] = { 0 };
	int ret;

	ret = opd_sc8547_read_block(sc, SC8547_REG_15, blk, 2);
	if (ret < 0)
		return ret;
	return (((blk[0] & SC8547_VBUS_POL_H_MASK) << 8) | blk[1]) *
	       SC8547_VBUS_ADC_LSB;
}

static int opd_sc8547_get_cp_vbat(struct opd_sc8547 *sc)
{
	u8 blk[2] = { 0 };
	int ret;

	ret = opd_sc8547_read_block(sc, SC8547_REG_1B, blk, 2);
	if (ret < 0)
		return ret;
	return ((blk[0] << 8) | blk[1]) * SC8547_VBAT_ADC_LSB;
}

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
static void opd_sc8547_update_data(struct opd_sc8547 *sc)
{
	u8 blk[4] = { 0 };
	u8 data = 0;
	int ret;

	opd_sc8547_read_byte(sc, SC8547_REG_0F, &data);
	sc->int_flag = data;

	/* adapter info (RX word from charger) + charge-pump enable state */
	{
		u8 ai[2] = { 0 };
		u8 reg07 = 0;

		if (opd_sc8547_read_block(sc, SC8547_REG_2E, ai, 2) >= 0)
			sc->adapter_info = ai[0] | (ai[1] << 8);
		if (opd_sc8547_read_byte(sc, SC8547_REG_07, &reg07) >= 0)
			sc->chg_en = !!(reg07 & SC8547_CHG_EN);
	}

	/* refresh the SOC every 10th poll (drives the current request) */
	if (sc->vooc_batt_psy && !(sc->vooc_soc_div++ % 10)) {
		union power_supply_propval val = { 0 };

		if (power_supply_get_property(sc->vooc_batt_psy,
					      POWER_SUPPLY_PROP_CAPACITY, &val) == 0)
			sc->vooc_soc = val.intval;
	}

	ret = opd_sc8547_read_block(sc, SC8547_REG_19, blk, 4);
	if (ret >= 0) {
		sc->cp_vsys = ((blk[0] << 8) | blk[1]) * SC8547_VOUT_ADC_LSB;
		sc->cp_vbat = ((blk[2] << 8) | blk[3]) * SC8547_VBAT_ADC_LSB;
	}

	ret = opd_sc8547_read_block(sc, SC8547_REG_13, blk, 4);
	if (ret >= 0) {
		sc->cp_ichg = ((blk[0] << 8) | blk[1]) * SC8547_IBUS_ADC_LSB;
		sc->cp_vbus =
			(((blk[2] & SC8547_VBUS_POL_H_MASK) << 8) | blk[3]) *
			SC8547_VBUS_ADC_LSB;
	}

	ret = opd_sc8547_read_block(sc, SC8547_REG_17, blk, 2);
	if (ret >= 0)
		sc->cp_vac =
			(((blk[0] & SC8547_VAC_POL_H_MASK) << 8) | blk[1]) *
			SC8547_VAC_ADC_LSB;
}

/* ------------------------------------------------------------------ */
/* mode register tables (ported from vendor sc8547_*_hw_setting)      */
/* ------------------------------------------------------------------ */

static int opd_sc8547_init_device(struct opd_sc8547 *sc)
{
	u8 reg_data;

	opd_sc8547_write_byte(sc, SC8547_REG_11, 0x00);	/* ADC disable */
	opd_sc8547_write_byte(sc, SC8547_REG_02, 0x01);	/* VAC_OVP 12V */
	opd_sc8547_write_byte(sc, SC8547_REG_04, 0x50);	/* VBUS_OVP 10V */
	reg_data = 0x20 | (sc->ovp_reg & 0x1f);
	opd_sc8547_write_byte(sc, SC8547_REG_00, reg_data);	/* VBAT_OVP */
	reg_data = 0x10 | (sc->ocp_reg & 0xf);
	opd_sc8547_write_byte(sc, SC8547_REG_05, reg_data);	/* IBUS_OCP 3.6A */
	opd_sc8547_write_byte(sc, SC8547_REG_01, 0xbf);
	opd_sc8547_write_byte(sc, SC8547_REG_2B, 0x00);	/* VOOC_CTRL off */
	opd_sc8547_write_byte(sc, SC8547_REG_3A, 0x60);
	opd_sc8547_update_bits(sc, SC8547_REG_09,
			       SC8547_IBUS_UCP_RISE_MASK_MASK,
			       1 << SC8547_IBUS_UCP_RISE_MASK_SHIFT);
	opd_sc8547_write_byte(sc, SC8547_REG_10, 0x02);	/* mask insert irq */
	opd_sc8547_write_byte(sc, SC8547A_ADDR_OTG_EN, 0x04);
	return 0;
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
	opd_sc8547_write_byte(sc, SC8547_REG_04, 0x50);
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
	opd_sc8547_set_sstimeout_ucp(sc, true);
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
	opd_sc8547_send_handshake(sc);
	return 0;
}

static int opd_sc8547_init_vooc(struct opd_sc8547 *sc)
{
	u8 value;

	opd_sc8547_reg_reset(sc, true);
	opd_sc8547_init_device(sc);
	opd_sc8547_write_word(sc, SC8547_REG_31, 0x0);
	opd_sc8547_read_byte(sc, SC8547_REG_3A, &value);
	opd_sc8547_write_byte(sc, SC8547_REG_3A, value | (1 << 6));
	opd_sc8547_write_byte(sc, SC8547_REG_21, 0x21);	/* dpdm */
	opd_sc8547_write_byte(sc, SC8547_REG_22, 0x00);
	opd_sc8547_write_byte(sc, SC8547_REG_33, 0xd1);
	opd_sc8547_write_byte(sc, SC8547_REG_30, 0x05);
	return 0;
}

static int opd_sc8547_svooc_hw_setting(struct opd_sc8547 *sc)
{
	u8 reg_data = 0x10 | (sc->ocp_reg & 0xf);

	opd_sc8547_write_byte(sc, SC8547_REG_02, 0x01);	/* VAC_OVP 12V */
	opd_sc8547_write_byte(sc, SC8547_REG_04, 0x50);	/* VBUS_OVP 10V */
	opd_sc8547_write_byte(sc, SC8547_REG_05, reg_data);	/* IBUS_OCP 3.6A */
	opd_sc8547_write_byte(sc, SC8547_REG_09, 0x13);	/* WD 1000ms */
	opd_sc8547_write_byte(sc, SC8547_REG_11, 0x80);	/* ADC_EN */
	opd_sc8547_write_byte(sc, SC8547_REG_0D, 0x70);
	opd_sc8547_write_byte(sc, SC8547_REG_33, 0xd1);	/* Loose_det */
	opd_sc8547_write_byte(sc, SC8547_REG_3A, 0x60);
	opd_sc8547_set_sstimeout_ucp(sc, false);
	return 0;
}

static int opd_sc8547_vooc_hw_setting(struct opd_sc8547 *sc)
{
	opd_sc8547_write_byte(sc, SC8547_REG_02, 0x01);
	opd_sc8547_write_byte(sc, SC8547_REG_04, 0x50);
	opd_sc8547_write_byte(sc, SC8547_REG_05, 0x1c);
	opd_sc8547_write_byte(sc, SC8547_REG_09, 0x93);
	opd_sc8547_write_byte(sc, SC8547_REG_11, 0x80);
	opd_sc8547_write_byte(sc, SC8547_REG_33, 0xd1);
	opd_sc8547_write_byte(sc, SC8547_REG_3A, 0x60);
	opd_sc8547_set_sstimeout_ucp(sc, false);
	return 0;
}

static int opd_sc8547_5v2a_hw_setting(struct opd_sc8547 *sc)
{
	opd_sc8547_write_byte(sc, SC8547_REG_02, 0x01);
	opd_sc8547_write_byte(sc, SC8547_REG_04, 0x50);
	opd_sc8547_write_byte(sc, SC8547_REG_07, 0x00);	/* CP off */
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
	opd_sc8547_write_byte(sc, SC8547_REG_07, 0x00);	/* CP off */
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
/* VBUS.  No IRQ line is wired up, so a delayed work polls REG_2E.     */
/* ------------------------------------------------------------------ */

#define VOOC_POLL_MS			20	/* REG_2E poll interval (ms) */

#define RXDATA_DONE_FLAG_MASK		0x02	/* vooc_flag bit1: new RX byte */
#define TXDATA_WR_FAIL_FLAG_MASK	0x08	/* vooc_flag bit3: txbuff write err */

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
#define VOOC_VBUS_HIGH_MARGIN		200

/* below this the adapter has not stepped VBUS up yet (first step is 8V) */
#define VOOC_BOOST_HINT_MV		6000

/*
 * Once the adapter has stepped up, close the charge-pump forward path even
 * if the voltage is still above the 2x window: a 2:1 pump is a current
 * source in practice, it pulls VBUS down to 2*vbatt by itself, which is
 * what turns our verdict back into NORMAL.
 */
#define VOOC_CHG_EN_MIN_MV		7000

/* battery-voltage encoding: vbatt = (mv - 3404) / 10, 7-bit */
#define VBATT_BASE_FOR_ADAPTER		3404
#define VBATT_DIV_FOR_ADAPTER		10
#define VBATT_MAX_FOR_ADAPTER		4654

/* requested charge-current code (tune per adapter / battery) */
#define SC8547_DEFAULT_CURRENT_EXPECT	0x28

/* individual TX bit masks (vendor oplus_voocphy.h) */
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

/* Force the IS_VUBS_OK answer for VOOC20: -1 = vendor diff logic, 0 = LOW,
 * 1 = NORMAL, 2 = HIGH.  The vbus ADC is disturbed by the adapter pulsing
 * VBUS between frames, so the vendor diff trips on noise; pinning the answer
 * lets the adapter advance deterministically.
 */
static int opd_vooc_force_vbus_st = 1;
module_param(opd_vooc_force_vbus_st, int, 0644);
MODULE_PARM_DESC(opd_vooc_force_vbus_st,
		 "IS_VUBS_OK answer: -1 vendor diff, 0 LOW, 1 NORMAL, 2 HIGH");

/* Vendor sets chg_en on a NORMAL vbus verdict, which closes the charge-pump
 * forward path while VBUS is still ~5V.  Off by default; use the debugfs
 * chg_on command once VBUS is high enough.
 */
static int opd_vooc_auto_chg_en;
module_param(opd_vooc_auto_chg_en, int, 0644);
MODULE_PARM_DESC(opd_vooc_auto_chg_en,
		 "enable the charge pump on a NORMAL vbus verdict");

/* GET_BATT_VOL: -1 = computed from the CP ADC, >=0 forces the 7-bit code.
 * Used to map how the adapter decodes the battery voltage it is told.
 */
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

/* Adapter identity we advertise on ASK_FASTCHG_ORNOT:
 *   0 = vendor auto-detect (VOOC3 probe, then lock VOOC20)
 *   1 = SVOOC   (R code 0x06, asks the adapter for SuperVOOC frames)
 *   2 = VOOC30  (R code 0x0C)
 *   3 = VOOC20  (R code 0x04)
 * SVOOC is the profile that lets the adapter raise VBUS to 9-20V for the
 * 67W path.
 */
static int opd_vooc_force_type;
module_param(opd_vooc_force_type, int, 0644);
MODULE_PARM_DESC(opd_vooc_force_type,
		 "0 auto, 1 SVOOC, 2 VOOC30, 3 VOOC20");

/* 7-bit current_expect field requested in ASK_CURRENT_LEVEL (SVOOC/VOOC30).
 */
/* Which bit of the 5-bit circuit-R field carries the fast-charge-allow flag.
 * 0 = the vendor's `R_L | (allow)` code path, 3 = tx0 bit6, the bit
 * oplus_voocphy_ap_allow_fastchg() actually tests.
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

/* Whether the SVOOC ASK_FASTCHG reply asserts the allow bit. */
static int opd_vooc_svooc_allow = 1;
module_param(opd_vooc_svooc_allow, int, 0644);
MODULE_PARM_DESC(opd_vooc_svooc_allow, "1 = assert allow in SVOOC ASK_FASTCHG");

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

static int opd_sc8547_vooc_send_tx(struct opd_sc8547 *sc)
{
	u16 val = ((u16)sc->vooc_tx_buff[0] << 8) | sc->vooc_tx_buff[1];
	int ret;

	/*
	 * Vendor send_mesg_to_adapter() ages exactly one of the three phase
	 * counters per transmitted frame, in this order.  The reply builders
	 * key their phase on the *pre*-decrement value, so this must run after
	 * the reply buffer has been built.
	 */
	if (sc->vooc_check_count)
		sc->vooc_check_count--;
	else if (sc->vooc_model_count)
		sc->vooc_model_count--;
	else if (sc->vooc_batt_sys)
		sc->vooc_batt_sys--;

	if (sc->vooc_move_head) {
		opd_sc8547_vooc_convert_tx_move(sc);
	} else {
		opd_sc8547_vooc_convert_tx(sc);
	}
	sc->vooc_move_head = false;
	val = ((u16)sc->vooc_tx_buff[0] << 8) | sc->vooc_tx_buff[1];
	ret = opd_sc8547_write_word(sc, SC8547_REG_2C, val);

	dev_info(&sc->client->dev, "vooc: reply tx REG_2C=0x%04x cmd=0x%02x\n",
		 val, sc->vooc_adapter_mesg);

	/* GET_BATT_VOL also latches the same word as pre-data (REG_31) */
	if (sc->vooc_adapter_mesg == VOOC_CMD_GET_BATT_VOL)
		opd_sc8547_write_word(sc, SC8547_REG_31, val);
	return ret;
}

/* Vendor vbus/vbatt sanity check (oplus_voocphy_vbus_vbatt_detect):
 * diff = cp_vbus - cp_vbat (x2 for SVOOC); <100mV LOW, >200mV HIGH,
 * otherwise NORMAL.  A NORMAL verdict with vbus/vbatt below 2V is forced
 * to HIGH for the first 3 occurrences (sensor warm-up), then accepted.
 */
static u8 opd_sc8547_vooc_cur_expect(struct opd_sc8547 *sc)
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

static u8 opd_sc8547_vooc_vbus_status(struct opd_sc8547 *sc)
{
	s32 diff;

	if (sc->vooc_adapter_type == ADAPTER_TYPE_SVOOC)
		diff = (s32)sc->cp_vbus - (s32)sc->cp_vbat * 2;
	else
		diff = (s32)sc->cp_vbus - (s32)sc->cp_vbat;

	/*
	 * Pre-boost hint: a VOOC3/SVOOC adapter that has granted fast charge
	 * asks IS_VUBS_OK *before* it steps VBUS up (its first step is 8V).
	 * At 5V every diff test says LOW, and a LOW answer makes the adapter
	 * hold back, so report NORMAL while VBUS is still far below the 2x
	 * target; the real comparison takes over once it has stepped up.
	 */
	if (sc->vooc_adapter_type != ADAPTER_TYPE_VOOC20 &&
	    sc->cp_vbus < VOOC_BOOST_HINT_MV)
		return VOOC_VBUS_NORMAL;

	if (diff < VOOC_VBUS_LOW_MARGIN) {
		sc->vooc_vbatt_err_count = 0;
		return VOOC_VBUS_LOW;
	}
	if (diff > VOOC_VBUS_HIGH_MARGIN) {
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

/* Reset the negotiation state (vendor oplus_voocphy_reset_voocphy on a
 * copycat/out-of-sequence adapter): back to the FIRST_FRAME gate with the
 * VOOC3 probe disarmed, and re-pulse the handshake.
 */
static void opd_sc8547_vooc_reset_state(struct opd_sc8547 *sc)
{
	sc->vooc_adapter_type = ADAPTER_TYPE_NONE;
	sc->vooc_head = 0;
	sc->vooc_move_head = false;
	sc->vooc_next_cmd = VOOC_CMD_ASK_FASTCHG_ORNOT;
	sc->vooc_detect_count = 0;
	sc->vooc_ask_vooc3_detect = false;
	sc->vooc_fastchg_allow = false;
	sc->vooc_ask_vol_again = false;
	sc->vooc_head_err_count = 0;
	sc->vooc_vbatt_err_count = 0;
	sc->vooc_start_valid_frame = false;
	sc->vooc_ignore_count = 0;
	sc->vooc_vooc30_frames = 0;
	sc->vooc_code_far = 0;
	sc->vooc_check_count = 0;
	sc->vooc_ask_check_count = ADAPTER_ASK_CHECK_COUNT;
	sc->vooc_check_ok = false;
	sc->vooc_allow_ready = false;
	sc->vooc_batt_sys_finished = false;
	sc->vooc_rand_start = false;
	sc->vooc_ask_cmd = 0;
	sc->vooc_model_count = 0;
	sc->vooc_model_ver = 0;
	sc->vooc_batt_sys = 0;
	opd_sc8547_send_handshake(sc);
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
	u8 present_l, present_h;

	sc->vooc_code_local = ((u16)h << 9) | ((u16)l << 1);

	present_l = (((l >> 6) & 0x1) << 0) | (((l >> 4) & 0x1) << 1) |
		    (((h >> 6) & 0x1) << 2) | (((l >> 0) & 0x1) << 3) |
		    (((h >> 0) & 0x1) << 4);
	present_h = (((h >> 4) & 0x1) << 0) | (((l >> 2) & 0x1) << 1);

	/* what to send on the next identification round */
	sc->vooc_code_present_l = (((l >> 3) & 0x1) << 0) |
				  (((h >> 5) & 0x1) << 1) |
				  (((l >> 5) & 0x1) << 2) |
				  (((h >> 1) & 0x1) << 3) |
				  (((h >> 2) & 0x1) << 4);
	sc->vooc_code_present_h = (((l >> 1) & 0x1) << 0) |
				  (((h >> 3) & 0x1) << 1);

	opd_sc8547_vooc_write_mesg(TX0_DET_BIT3_TO_BIT7_MASK, tx0, present_l);
	opd_sc8547_vooc_write_mesg(TX1_DET_BIT0_TO_BIT1_MASK, tx1, present_h);

	dev_info(&sc->client->dev,
		 "vooc: id code local=0x%03x rand l=0x%02x h=0x%02x present=0x%02x/0x%02x\n",
		sc->vooc_code_local, l, h, present_l, present_h);
}

/* Vendor oplus_voocphy_handle_identification_cmd: the SVOOC/VOOC30 adapter
 * asks for the identity proof; pick a fresh nonce and start the 6-frame
 * verification exchange.
 */
static void opd_sc8547_vooc_handle_identification(struct opd_sc8547 *sc)
{
	u16 rnd = 0;

	if (sc->vooc_ask_check_count == 0 || !sc->vooc_rand_start) {
		dev_info(&sc->client->dev,
			 "vooc: identification ignored (count=%u rand_start=%d)\n",
			sc->vooc_ask_check_count, sc->vooc_rand_start);
		return;
	}

	sc->vooc_ask_check_count--;
	get_random_bytes(&rnd, sizeof(rnd));
	sc->vooc_rand_l = (u8)rnd & 0x7F;
	sc->vooc_rand_h = (u8)(rnd >> 8) & 0x7F;

	/*
	 * Vendor: hand the next frames to the six-frame echo-back
	 * verification.  The adapter answers IDENTIFICATION by transmitting
	 * the phone's own 7-bit nonce back, four bits per frame (with tx0
	 * bit5 used as the ack), and only a matching echo sets
	 * adapter_check_ok.  Staying out of this phase leaves the adapter
	 * unconvinced and it restarts the whole negotiation forever.
	 */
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

	dev_info(&sc->client->dev, "vooc: check_commu cnt=%u mesg=0x%02x far=0x%03x\n",
		 sc->vooc_check_count, sc->vooc_adapter_mesg, sc->vooc_code_far);

	switch (sc->vooc_check_count) {
	case 5:
		opd_sc8547_vooc_write_mesg(TX0_DET_BIT3_TO_BIT7_MASK, tx0,
					   sc->vooc_code_present_l);
		opd_sc8547_vooc_write_mesg(TX1_DET_BIT0_TO_BIT1_MASK, tx1,
					   sc->vooc_code_present_h);
		break;
	case 4:
		sc->vooc_code_far = (u16)sc->vooc_adapter_mesg << 12;
		opd_sc8547_vooc_write_mesg(TX0_DET_BIT5_MASK, tx0, BIT_ACTIVE);
		break;
	case 3:
		sc->vooc_code_far |= (u16)sc->vooc_adapter_mesg << 8;
		opd_sc8547_vooc_write_mesg(TX0_DET_BIT5_MASK, tx0, BIT_ACTIVE);
		break;
	case 2:
		sc->vooc_code_far |= (u16)sc->vooc_adapter_mesg << 4;
		opd_sc8547_vooc_write_mesg(TX0_DET_BIT5_MASK, tx0, BIT_ACTIVE);
		break;
	case 1:
		sc->vooc_code_far |= (u16)sc->vooc_adapter_mesg;
		sc->vooc_code_far &= 0xfefe;
		if (sc->vooc_code_far == sc->vooc_code_local) {
			sc->vooc_check_ok = true;
			dev_info(&sc->client->dev, "vooc: adapter check ok\n");
		} else {
			dev_warn(&sc->client->dev,
				 "vooc: adapter check fail far=0x%03x local=0x%03x\n",
				sc->vooc_code_far, sc->vooc_code_local);
		}
		opd_sc8547_vooc_write_mesg(TX0_DET_BIT5_MASK, tx0, BIT_ACTIVE);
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
	sc->vooc_model_count = ADAPTER_MODEL_TIMES;
	sc->vooc_ask_cmd = VOOC_CMD_TELL_MODEL_PROCESS;
	opd_sc8547_vooc_write_mesg(TX0_DET_BIT4_MASK, &sc->vooc_tx_buff[0],
				   BIT_ACTIVE);
	opd_sc8547_vooc_write_mesg(TX0_DET_BIT6_MASK, &sc->vooc_tx_buff[0],
				   BIT_ACTIVE);
	dev_info(&sc->client->dev, "vooc: tell_model\n");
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
	sc->vooc_batt_sys = BATT_SYS_ARRAY + 1;
	sc->vooc_ask_cmd = VOOC_CMD_ASK_BATT_SYS_PROCESS;
	opd_sc8547_vooc_write_mesg(TX0_DET_BIT3_TO_BIT6_MASK,
				   &sc->vooc_tx_buff[0], BATT_SYS_VOL_CUR_PAIR);
	dev_info(&sc->client->dev, "vooc: ask_bat_model\n");
}

/* Vendor oplus_voocphy_handle_ask_bat_model_process_cmd: replay the curve
 * rows bottom-up, one row per adapter frame.
 */
static void opd_sc8547_vooc_handle_batt_sys_process(struct opd_sc8547 *sc)
{
	u8 idx;

	if (sc->vooc_batt_sys == 0 || sc->vooc_batt_sys > BATT_SYS_ARRAY)
		return;

	idx = sc->vooc_batt_sys - 1;
	opd_sc8547_vooc_write_mesg(TX0_DET_BIT3_TO_BIT7_MASK,
				   &sc->vooc_tx_buff[0],
				   opd_svooc_batt_sys_curve[idx][0]);
	opd_sc8547_vooc_write_mesg(TX1_DET_BIT0_TO_BIT1_MASK,
				   &sc->vooc_tx_buff[1],
				   opd_svooc_batt_sys_curve[idx][1]);
	if (sc->vooc_batt_sys == 1) {
		sc->vooc_ask_cmd = VOOC_CMD_UNKNOWN;
		/*
		 * Vendor: the last curve row ends the battery-sys exchange and is
		 * where the phy finally sets fastchg_allow.  From here on the
		 * ASK_FASTCHG reply carries the allow bit, which is what the
		 * adapter waits for before it raises VBUS.
		 */
		sc->vooc_fastchg_allow = true;
		sc->vooc_batt_sys_finished = true;
		sc->vooc_allow_ready = true;
		dev_info(&sc->client->dev,
			 "vooc: batt_sys done, fastchg_allow set (model=0x%02x)\n",
			sc->vooc_model_ver);
	}
}

/* Vendor reply_adapter_mesg + the four VOOC20 command handlers. */
static void opd_sc8547_vooc_reply(struct opd_sc8547 *sc)
{
	u8 *tx0 = &sc->vooc_tx_buff[0];
	u8 *tx1 = &sc->vooc_tx_buff[1];
	u8 allow = sc->vooc_fastchg_allow ? BIT_ACTIVE : BIT_SLEEP;

	/* clear data bits, then stamp the inverted frame head */
	*tx0 &= ~TX0_DET_BIT3_TO_BIT7_MASK;
	*tx1 &= ~TX1_DET_BIT0_TO_BIT1_MASK;
	opd_sc8547_vooc_write_mesg(VOOC_INVERT_HEAD_MASK, tx0, sc->vooc_head);

	/* The verification exchange is a phone-driven phase: the adapter's next
	 * frames carry code nibbles, not commands, so the dispatcher stays
	 * pinned to ADAPTER_CHECK_COMMU_PROCESS until the code is complete.
	 */
	if (sc->vooc_ask_cmd != VOOC_CMD_ADAPTER_CHECK_COMMU_PROCESS &&
	    sc->vooc_ask_cmd != VOOC_CMD_TELL_MODEL_PROCESS &&
	    sc->vooc_ask_cmd != VOOC_CMD_ASK_BATT_SYS_PROCESS)
		sc->vooc_ask_cmd = sc->vooc_adapter_mesg;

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
			if (sc->vooc_vooc30_frames >= 2)
				sc->vooc_fastchg_allow = true;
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
			u8 sallow = (opd_vooc_svooc_allow && sc->vooc_fastchg_allow) ?
				    BIT_ACTIVE : BIT_SLEEP;
			u8 allow_bit = (u8)clamp_val(opd_vooc_allow_bit, 0, 4);
			u8 allow_val = sallow ? (u8)(1u << allow_bit) : 0;

			/*
			 * SuperVOOC identity: answer the circuit-R signature and arm
			 * the identification handshake that follows ASK_FASTCHG.
			 * The fast-charge-allow flag lives inside the 5-bit R field;
			 * which of its bits the adapter watches is not documented, so
			 * it is selectable (0 = vendor code path, 3 = tx0 bit6 which
			 * is what oplus_voocphy_ap_allow_fastchg() tests).
			 */
			if (opd_vooc_force_r >= 0)
				r_l = (u8)opd_vooc_force_r & 0x1F;
			opd_sc8547_vooc_write_mesg(TX0_DET_BIT3_TO_BIT7_MASK,
						   tx0, r_l | allow_val);
			opd_sc8547_vooc_write_mesg(TX1_DET_BIT0_TO_BIT1_MASK,
						   tx1, r_h);
			sc->vooc_rand_start = true;
			sc->vooc_next_cmd = sallow ? VOOC_CMD_IDENTIFICATION :
						  VOOC_CMD_ASK_FASTCHG_ORNOT;
			dev_info(&sc->client->dev,
				 "vooc: SVOOC ask_fastchg R=0x%02x/0x%02x allow=%u bit=%u\n",
				r_l, r_h, sallow, allow_bit);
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
		opd_sc8547_vooc_handle_batt_sys_process(sc);
		break;
	case VOOC_CMD_ADAPTER_CHECK_COMMU_PROCESS:
		opd_sc8547_vooc_handle_check_commu(sc);
		break;
	case VOOC_CMD_IS_VUBS_OK:
		/* vendor oplus_voocphy_set_is_vbus_ok_predata(): latch the
		 * per-adapter pre-data word the chip emits for this frame.
		 * VOOC2-head adapters we locked to VOOC20 already get 0xa002
		 * in the ap_allow_fastchg branch.
		 */
		if (sc->vooc_adapter_type != ADAPTER_TYPE_VOOC20) {
			u16 predata = sc->vooc_adapter_type == ADAPTER_TYPE_SVOOC ?
				IS_VUBS_OK_PREDATA_SVOOC :
				IS_VUBS_OK_PREDATA_VOOC30;

			opd_sc8547_write_word(sc, SC8547_REG_31, predata);
			dev_info(&sc->client->dev,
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
			if (opd_vooc_auto_chg_en) {
				opd_sc8547_set_chg_enable(sc, true);
				sc->chg_en = true;
			}
			sc->vooc_next_cmd = VOOC_CMD_ASK_CURRENT_LEVEL;
		} else {
			opd_sc8547_vooc_write_mesg(TX0_DET_BIT5_MASK, tx0,
						   BIT_ACTIVE);
		}
		dev_info(&sc->client->dev,
			 "vooc: IS_VUBS_OK vbus=%dmV vbat=%dmV status=%u\n",
			 sc->cp_vbus, sc->cp_vbat, sc->vooc_vbus_status);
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
			dev_info(&sc->client->dev,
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
		} else {
			/* non-VOOC20: 7-bit (vbatt-3404)/10 encoding */
			u8 vbatt, dtl, dth;
			s32 v = (s32)sc->cp_vbat - VBATT_BASE_FOR_ADAPTER;
			s32 max = (VBATT_MAX_FOR_ADAPTER -
				     VBATT_BASE_FOR_ADAPTER) / VBATT_DIV_FOR_ADAPTER;

			vbatt = v / VBATT_DIV_FOR_ADAPTER;
			if (vbatt < 0)
				vbatt = 0;
			if (vbatt > max)
				vbatt = max;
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
			dev_info(&sc->client->dev,
				 "vooc: SVOOC get_batt_vol vbat=%dmV code=%u 0x%02x/0x%02x\n",
				 sc->cp_vbat, vbatt, dtl, dth);
		}
		break;
	default:
		break;
	}

	/* sending (convert + phase counters) happens inside send_tx */
	opd_sc8547_vooc_send_tx(sc);

	/* vendor ap_allow_fastchg gate: an ASK_FASTCHG reply carrying tx0
	 * bit6 latches the IS_VUBS_OK pre-data and switches the pump to
	 * VOOC hardware settings (oplus_voocphy_svooc_commu_with_voocphy).
	 */
	if (sc->vooc_adapter_mesg == VOOC_CMD_ASK_FASTCHG_ORNOT &&
	    (*tx0 & AP_ALLOW_FASTCHG)) {
		if (sc->vooc_adapter_type == ADAPTER_TYPE_VOOC20) {
			opd_sc8547_write_word(sc, SC8547_REG_31,
					      IS_VUBS_OK_PREDATA_VOOC20);
			dev_info(&sc->client->dev,
				 "vooc: ap_allow_fastchg -> predata 0x%04x + vooc hw_setting\n",
				 IS_VUBS_OK_PREDATA_VOOC20);
			opd_sc8547_vooc_hw_setting(sc);
		} else if (sc->vooc_adapter_type == ADAPTER_TYPE_SVOOC) {
			opd_sc8547_write_word(sc, SC8547_REG_31,
					      IS_VUBS_OK_PREDATA_SVOOC);
			opd_sc8547_svooc_hw_setting(sc);
			dev_info(&sc->client->dev,
				 "vooc: ap_allow_fastchg -> svooc hw_setting + predata 0x%04x\n",
				 IS_VUBS_OK_PREDATA_SVOOC);
		} else {
			opd_sc8547_vooc_hw_setting(sc);
		}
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

	/* vendor quirk: head==VOOC2 && move==VOOC3 -> prefer vooc_head */
	if (head == VOOC2_HEAD && move == VOOC3_HEAD)
		move = 0;

	/* FIRST_FRAME gate: negotiation only starts on 0xa8.  An adapter that
	 * binds straight into the SVOOC profile sends 0x88 instead, so accept
	 * that too when the SVOOC identity is forced.
	 */
	if (!sc->vooc_start_valid_frame) {
		if (rx == VOOC_FIRST_FRAME ||
		    (opd_vooc_force_type == ADAPTER_TYPE_SVOOC &&
		     rx == VOOC_FIRST_FRAME_SVOOC)) {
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

	if (head == SVOOC_HEAD || move == SVOOC_HEAD) {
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
	} else {
		sc->vooc_head_err_count++;
		dev_warn(&sc->client->dev,
			 "vooc: unknown frame head rx=0x%02x (head=%u move=%u), err %u\n",
			 rx, head, move, sc->vooc_head_err_count);
		if (sc->vooc_head_err_count >= VOOC_HEAD_ERR_NUM) {
			dev_info(&sc->client->dev,
				 "vooc: head errors, reset negotiation\n");
			opd_sc8547_vooc_reset_state(sc);
		}
		return;
	}

	sc->vooc_head_err_count = 0;

	/* Optional identity override: advertise a fixed adapter profile instead
	 * of running the vendor VOOC3 probe dance.  Lets a 67W adapter be asked
	 * for the SVOOC profile (R code 0x06) without rebuilding.
	 */
	if (opd_vooc_force_type > 0) {
		sc->vooc_detect_count = 0;
		sc->vooc_ask_vooc3_detect = true;
		sc->vooc_fastchg_allow = true;
		switch (opd_vooc_force_type) {
		case ADAPTER_TYPE_SVOOC:
			sc->vooc_adapter_type = ADAPTER_TYPE_SVOOC;
			sc->vooc_head = SVOOC_INVERT_HEAD;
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

	dev_info(&sc->client->dev,
		 "vooc: frame rx=0x%02x type=%u move=%u cmd=0x%02x (probe=%u count=%u allow=%d)\n",
		 rx, sc->vooc_adapter_type, sc->vooc_move_head, cmd,
		 sc->vooc_ask_vooc3_detect, sc->vooc_detect_count,
		 sc->vooc_fastchg_allow);

	/* fresh telemetry before the vbus/vbatt sanity check */
	opd_sc8547_update_data(sc);

	/*
	 * Close the charge-pump forward path once the adapter has stepped VBUS
	 * up, whichever frame we happen to be answering: a 2:1 pump is a
	 * current source in practice and pulls the rail down to 2*vbatt on its
	 * own, which is what makes the voltage verdict settle on NORMAL.
	 */
	if (opd_vooc_auto_chg_en && !sc->chg_en &&
	    sc->cp_vbus >= VOOC_CHG_EN_MIN_MV) {
		if (opd_sc8547_set_chg_enable(sc, true) >= 0)
			sc->chg_en = true;
	}

	opd_sc8547_vooc_reply(sc);
}

static void opd_sc8547_vooc_poll(struct work_struct *work)
{
	struct opd_sc8547 *sc =
		container_of(work, struct opd_sc8547, vooc_work.work);
	u8 buf[2];
	int ret;

	if (!sc->vooc_negotiating)
		return;

	ret = opd_sc8547_read_block(sc, SC8547_REG_2E, buf, 2);
	if (ret >= 0) {
		u8 rx = buf[0];
		u8 flag = buf[1];

		sc->adapter_info = rx | (flag << 8);
		/*
		 * Vendor (oplus_ap_voocphy.c:4124) keys the RX handler purely on
		 * RXDATA_DONE: reading REG_2E clears the flag, so every distinct
		 * frame is seen exactly once.  The adapter re-sends identical
		 * bytes (0xa8 repeats during the VOOC3 probe dance), so an rx
		 * value de-dup would silently drop every retry.
		 */
		if (flag & RXDATA_DONE_FLAG_MASK) {
			sc->vooc_last_rx = rx;
			if (flag & TXDATA_WR_FAIL_FLAG_MASK)
				sc->vooc_tx_fail_count++;
			opd_sc8547_vooc_handle_frame(sc, rx);
		}
	}

	schedule_delayed_work(&sc->vooc_work, msecs_to_jiffies(VOOC_POLL_MS));
}

/* Arm the VOOC handshake: route D+/D- to the charge pump, run the vendor
 * init_vooc sequence and pulse REG_2B (0x81) to start negotiation.  The
 * adapter then raises VBUS; success is polled via INT_FLAG2 (bit6/7).
 */
static int opd_sc8547_vooc_start(struct opd_sc8547 *sc)
{
	int ret;

	opd_sc8547_set_dpdm_route(sc, true);
	ret = opd_sc8547_init_vooc(sc);
	if (ret)
		return ret;
	opd_sc8547_send_handshake(sc);
	sc->hs_state = HS_WAIT;
	sc->protocol_on = true;

	/* battery SOC drives the current request we advertise */
	if (!sc->vooc_batt_psy)
		sc->vooc_batt_psy = power_supply_get_by_name("mt6375-battery");
	if (sc->vooc_batt_psy) {
		union power_supply_propval val = { 0 };

		if (power_supply_get_property(sc->vooc_batt_psy,
					      POWER_SUPPLY_PROP_CAPACITY, &val) == 0)
			sc->vooc_soc = val.intval;
	}

	/* Phase 4: arm the negotiation state machine */
	sc->vooc_tx_buff[0] = 0;
	sc->vooc_tx_buff[1] = 0;
	sc->vooc_adapter_type = ADAPTER_TYPE_NONE;
	sc->vooc_head = 0;
	sc->vooc_move_head = false;
	sc->vooc_adapter_mesg = 0;
	sc->vooc_next_cmd = VOOC_CMD_ASK_FASTCHG_ORNOT;
	sc->vooc_vbus_status = VOOC_VBUS_NORMAL;
	sc->vooc_last_rx = 0;
	sc->vooc_current_expect = (u8)clamp_val(opd_vooc_current_expect, 0, 0x7f);
	sc->vooc_fastchg_allow = false;	/* armed by the VOOC3 probe */
	sc->vooc_negotiating = true;
	sc->vooc_detect_count = 0;
	sc->vooc_ask_vooc3_detect = false;
	sc->vooc_ask_vol_again = false;
	sc->vooc_head_err_count = 0;
	sc->vooc_vbatt_err_count = 0;
	sc->vooc_start_valid_frame = false;
	sc->vooc_ignore_count = 0;
	sc->vooc_vooc30_frames = 0;
	schedule_delayed_work(&sc->vooc_work, msecs_to_jiffies(VOOC_POLL_MS));

	dev_info(&sc->client->dev,
		 "VOOC handshake armed (DPDM->CP, REG_2B=0x81), negotiation started\n");
	return 0;
}

static int opd_sc8547_vooc_stop(struct opd_sc8547 *sc)
{
	sc->vooc_negotiating = false;
	cancel_delayed_work_sync(&sc->vooc_work);
	opd_sc8547_write_byte(sc, SC8547_REG_2B, 0x00);	/* vooc off */
	opd_sc8547_set_chg_enable(sc, false);
	sc->chg_en = false;
	opd_sc8547_set_dpdm_route(sc, false);		/* back to AP */
	sc->hs_state = HS_IDLE;
	sc->protocol_on = false;
	dev_info(&sc->client->dev, "VOOC handshake stopped (DPDM->AP)\n");
	return 0;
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

static const struct file_operations opd_sc8547_dbg_mode_fops = {
	.owner		= THIS_MODULE,
	.open		= opd_sc8547_dbg_mode_open,
	.write		= opd_sc8547_dbg_mode_write,
};

static int opd_sc8547_dbg_telemetry_show(struct seq_file *s, void *v)
{
	struct opd_sc8547 *sc = s->private;

	opd_sc8547_update_data(sc);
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

	if (!strncmp(kbuf, "start", 5)) {
		ret = opd_sc8547_vooc_start(sc);
		return ret ? ret : (ssize_t)count;
	}
	if (!strncmp(kbuf, "stop", 4)) {
		ret = opd_sc8547_vooc_stop(sc);
		return ret ? ret : (ssize_t)count;
	}
	if (!strncmp(kbuf, "chg_on", 6)) {
		ret = opd_sc8547_set_chg_enable(sc, true);
		return ret ? ret : (ssize_t)count;
	}
	if (!strncmp(kbuf, "chg_off", 6)) {
		ret = opd_sc8547_set_chg_enable(sc, false);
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

	/* refresh telemetry and, while armed, the handshake flags */
	opd_sc8547_update_data(sc);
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
	seq_printf(s, "probe=%d count=%u allow=%d vol_again=%d vbus_st=%u gate=%u ign=%u txfail=%u seq=%u\n",
		   sc->vooc_ask_vooc3_detect, sc->vooc_detect_count,
		   sc->vooc_fastchg_allow, sc->vooc_ask_vol_again,
		   sc->vooc_vbus_status, sc->vooc_start_valid_frame,
		   sc->vooc_ignore_count, sc->vooc_tx_fail_count,
		   sc->vooc_seq_mismatch);
	seq_printf(s, "adv=%u\n", sc->vooc_adv_count);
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

	sc->dbg_dir = debugfs_create_dir(dev_name(&client->dev), NULL);
	debugfs_create_file("registers", 0600, sc->dbg_dir, sc,
			    &opd_sc8547_dbg_reg_fops);
	debugfs_create_file("mode", 0200, sc->dbg_dir, sc,
			    &opd_sc8547_dbg_mode_fops);
	debugfs_create_file("telemetry", 0400, sc->dbg_dir, sc,
			    &opd_sc8547_dbg_telemetry_fops);
	debugfs_create_file("vooc", 0600, sc->dbg_dir, sc,
			    &opd_sc8547_dbg_vooc_fops);

	dev_info(&client->dev,
		 "SC8547A probed (register layer + VOOC handshake, Phase 3)\n");
	return 0;
}

static void opd_sc8547_remove(struct i2c_client *client)
{
	struct opd_sc8547 *sc = i2c_get_clientdata(client);

	/* r8 fix (r7 freeze root cause): the 20ms negotiation work must be
	 * cancelled before the module text goes away.  On r7 an rmmod during
	 * an active negotiation left vooc_work pending; it fired into freed
	 * module memory (IABT oops -> panic -> reboot).
	 */
	sc->vooc_negotiating = false;
	cancel_delayed_work_sync(&sc->vooc_work);
	if (sc->protocol_on) {
		opd_sc8547_write_byte(sc, SC8547_REG_2B, 0x00);
		opd_sc8547_set_chg_enable(sc, false);
		sc->chg_en = false;
		opd_sc8547_set_dpdm_route(sc, false);
		sc->protocol_on = false;
		sc->hs_state = HS_IDLE;
	}
	debugfs_remove_recursive(sc->dbg_dir);
}

static const struct of_device_id opd_sc8547_of_match[] = {
	{ .compatible = "oplus,sc8547a" },
	{ }
};
MODULE_DEVICE_TABLE(of, opd_sc8547_of_match);

static const struct i2c_device_id opd_sc8547_id[] = {
	{ "oplus,sc8547a", 0 },
	{ }
};
MODULE_DEVICE_TABLE(i2c, opd_sc8547_id);

static struct i2c_driver opd_sc8547_driver = {
	.driver = {
		.name		= "opd-sc8547a",
		.of_match_table	= opd_sc8547_of_match,
	},
	.probe		= opd_sc8547_probe,
	.remove		= opd_sc8547_remove,
	.id_table	= opd_sc8547_id,
};

module_i2c_driver(opd_sc8547_driver);

MODULE_DESCRIPTION("SC SC8547A charge-pump / VOOC-PHY register driver (OPD2407)");
MODULE_LICENSE("GPL");