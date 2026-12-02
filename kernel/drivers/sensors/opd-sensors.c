// SPDX-License-Identifier: GPL-2.0
/*
 * OPD2407 (OnePlus Ace 5 / MT6897 "dunhuang") discrete sensors.
 *
 * The vendor runs all discrete sensors behind the SCP sensor hub:
 *
 *   BMI3xy   accelerometer + gyroscope   SCP SPI1, pins 54..57  (CK/CS/MI/MO)
 *   STK37660 ambient light / colour      SCP I2C3, pins 171/172, addr 0x48
 *   MXG4300  magnetometer                SCP I2C0, pins 165/166, addr 0x0c
 *
 * mainline has no SCP sensor-hub client, so the AP drives the same pins as
 * GPIO bit-bang buses.  The parts stay powered by the always-on PMIC rails,
 * exactly as the vendor firmware leaves them.
 *
 * The BMI323 register map (and the undocumented 0x41 chip-id variant that is
 * fitted here) matches the in-tree bmi323 driver; only a minimal direct-mode
 * subset is implemented because the feature engine is not needed.
 *
 * STK37660: Sensortek, PDT_ID 0x25 at register 0x3e, fixed address 0x48.
 */
#include <linux/delay.h>
#include <linux/device.h>
#include <linux/err.h>
#include <linux/gpio.h>
#include <linux/input.h>
#include <linux/interrupt.h>
#include <linux/io.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/platform_device.h>
#include <linux/slab.h>

#include <linux/iio/iio.h>

/* ------------------------------------------------------------------ */
/* Board wiring (global Linux GPIO numbers = 512 + pinctrl pin number) */

static int spi_ck = 566;	/* pin 54, SPI1_CK */
static int spi_cs = 567;	/* pin 55, SPI1_CS */
static int spi_mi = 568;	/* pin 56, SPI1_MI */
static int spi_mo = 569;	/* pin 57, SPI1_MO */
static int als_scl = 683;	/* pin 171, SCP I2C3 SCL */
static int als_sda = 684;	/* pin 172, SCP I2C3 SDA */
static int als_addr = 0x48;
static int mag_scl = 677;	/* pin 165, SCP I2C0 SCL */
static int mag_sda = 678;	/* pin 166, SCP I2C0 SDA */
static int mag_addr = 0x0c;
static int hall_gpio = 513;	/* pin 1, MHA100KN hall switch, active low */

module_param(spi_ck, int, 0444);
module_param(spi_cs, int, 0444);
module_param(spi_mi, int, 0444);
module_param(spi_mo, int, 0444);
module_param(als_scl, int, 0444);
module_param(als_sda, int, 0444);
module_param(als_addr, int, 0444);
module_param(mag_scl, int, 0444);
module_param(mag_sda, int, 0444);
module_param(mag_addr, int, 0444);
module_param(hall_gpio, int, 0444);
MODULE_PARM_DESC(spi_ck, "BMI3xy SPI clock GPIO (default 566)");
MODULE_PARM_DESC(spi_cs, "BMI3xy SPI chip-select GPIO (default 567)");
MODULE_PARM_DESC(spi_mi, "BMI3xy SPI MISO GPIO (default 568)");
MODULE_PARM_DESC(spi_mo, "BMI3xy SPI MOSI GPIO (default 569)");
MODULE_PARM_DESC(als_scl, "STK37660 I2C SCL GPIO (default 683)");
MODULE_PARM_DESC(als_sda, "STK37660 I2C SDA GPIO (default 684)");
MODULE_PARM_DESC(als_addr, "STK37660 7-bit I2C address (default 0x48)");
MODULE_PARM_DESC(mag_scl, "MXG4300 I2C SCL GPIO (default 677)");
MODULE_PARM_DESC(mag_sda, "MXG4300 I2C SDA GPIO (default 678)");
MODULE_PARM_DESC(mag_addr, "MXG4300 7-bit I2C address (default 0x0c)");
MODULE_PARM_DESC(hall_gpio, "MHA100KN hall switch GPIO (default 513)");

/* ------------------------------------------------------------------ */
/* iocfg pull configuration                                            */
/*
 * pinctrl-mt6897 has no per-pin pin_config_set(), so gpiod_set_config()
 * returns -ENOTSUPP.  Write the iocfg pull bits directly instead.
 * The tables below come from pinctrl-mt6897.c (PU/PD register + bit).
 */
struct opd_bb_pull {
	u32 base;
	u16 pu_off;
	u16 pd_off;
	u8 bit;
	bool valid;
};

static const struct opd_bb_pull opd_bb_pulls[] = {
	[1] = { 0x11f20000, 0xc0, 0xa0, 30, true },
	[54] = { 0x11f20000, 0xd0, 0xb0, 7, true },
	[55] = { 0x11f20000, 0xd0, 0xb0, 8, true },
	[56] = { 0x11f20000, 0xd0, 0xb0, 9, true },
	[57] = { 0x11f20000, 0xd0, 0xb0, 10, true },
	[165] = { 0x11f20000, 0xd0, 0xb0, 1, true },
	[166] = { 0x11f20000, 0xd0, 0xb0, 4, true },
	[171] = { 0x11f20000, 0xd0, 0xb0, 3, true },
	[172] = { 0x11f20000, 0xd0, 0xb0, 6, true },
};

static int opd_bb_pull_up(int gpio)
{
	int pin = gpio - 512;
	const struct opd_bb_pull *p;
	void __iomem *base;
	u32 v;

	if (pin < 0 || pin >= ARRAY_SIZE(opd_bb_pulls) ||
	    !opd_bb_pulls[pin].valid)
		return -EINVAL;

	p = &opd_bb_pulls[pin];
	base = ioremap(p->base, 0x1000);
	if (!base)
		return -ENOMEM;

	v = readl(base + p->pu_off);
	writel(v | BIT(p->bit), base + p->pu_off);
	v = readl(base + p->pd_off);
	writel(v & ~BIT(p->bit), base + p->pd_off);

	iounmap(base);
	return 0;
}

/* ------------------------------------------------------------------ */
/* Bit-banged SPI (mode 0)                                             */

struct opd_spi {
	int ck, cs, mi, mo;
	struct mutex lock;
	bool ready;
};

static inline void opd_spi_ck(struct opd_spi *s, int v)
{
	gpio_direction_output(s->ck, v);
}

static void opd_spi_xfer(struct opd_spi *s, const u8 *tx, u8 *rx, int len)
{
	int i, b;

	for (i = 0; i < len; i++) {
		u8 out = tx[i], in = 0;

		for (b = 7; b >= 0; b--) {
			gpio_direction_output(s->mo, (out >> b) & 1);
			udelay(1);
			opd_spi_ck(s, 1);
			udelay(1);
			if (rx && gpio_get_value(s->mi))
				in |= BIT(b);
			opd_spi_ck(s, 0);
			udelay(1);
		}
		if (rx)
			rx[i] = in;
	}
}

static int opd_spi_read(struct opd_spi *s, u8 reg, void *buf, int len)
{
	u8 tx[2 + 64] = { 0x80 | (reg & 0x7f) };
	u8 rx[2 + 64];
	int n = len + 2;	/* address byte + one SPI dummy + payload */
	int ret = 0;

	if (n > (int)sizeof(tx))
		return -EINVAL;

	mutex_lock(&s->lock);
	if (!s->ready) {
		ret = -ENODEV;
		goto out;
	}
	gpio_direction_output(s->cs, 0);
	udelay(2);
	opd_spi_xfer(s, tx, rx, n);
	gpio_direction_output(s->cs, 1);
	udelay(2);
	memcpy(buf, rx + 2, len);
out:
	mutex_unlock(&s->lock);
	return ret;
}

static int opd_spi_write16(struct opd_spi *s, u8 reg, u16 val)
{
	u8 tx[3] = { reg & 0x7f, val & 0xff, val >> 8 };
	int ret = 0;

	mutex_lock(&s->lock);
	if (!s->ready) {
		ret = -ENODEV;
		goto out;
	}
	gpio_direction_output(s->cs, 0);
	udelay(2);
	opd_spi_xfer(s, tx, NULL, sizeof(tx));
	gpio_direction_output(s->cs, 1);
	udelay(2);
out:
	mutex_unlock(&s->lock);
	return ret;
}

static int opd_spi_gpio_init(struct opd_spi *s)
{
	int ret;

	ret = gpio_request(s->ck, "opd-spi-ck");
	if (ret)
		return ret;
	ret = gpio_request(s->cs, "opd-spi-cs");
	if (ret)
		goto err_ck;
	ret = gpio_request(s->mi, "opd-spi-mi");
	if (ret)
		goto err_cs;
	ret = gpio_request(s->mo, "opd-spi-mo");
	if (ret)
		goto err_mi;

	opd_bb_pull_up(s->ck);
	opd_bb_pull_up(s->cs);
	opd_bb_pull_up(s->mi);
	opd_bb_pull_up(s->mo);

	gpio_direction_input(s->mi);
	gpio_direction_output(s->cs, 1);
	gpio_direction_output(s->ck, 0);
	mutex_init(&s->lock);
	s->ready = true;
	return 0;

err_mi:
	gpio_free(s->mi);
err_cs:
	gpio_free(s->cs);
err_ck:
	gpio_free(s->ck);
	return ret;
}

static void opd_spi_gpio_exit(struct opd_spi *s)
{
	if (!s->ready)
		return;
	s->ready = false;
	gpio_direction_output(s->cs, 1);
	gpio_free(s->mo);
	gpio_free(s->mi);
	gpio_free(s->cs);
	gpio_free(s->ck);
}

/* ------------------------------------------------------------------ */
/* Bit-banged I2C                                                      */

struct opd_i2c {
	int scl, sda;
	u16 addr;
	struct mutex lock;
	bool ready;
};

static inline void opd_i2c_scl(struct opd_i2c *i, int v)
{
	gpio_direction_output(i->scl, v);
	udelay(3);
}

static inline void opd_i2c_sda(struct opd_i2c *i, int v)
{
	if (v)
		gpio_direction_input(i->sda);
	else
		gpio_direction_output(i->sda, 0);
	udelay(2);
}

static inline int opd_i2c_sda_get(struct opd_i2c *i)
{
	return gpio_get_value(i->sda);
}

static void opd_i2c_start(struct opd_i2c *i)
{
	opd_i2c_sda(i, 1);
	opd_i2c_scl(i, 1);
	opd_i2c_sda(i, 0);
	opd_i2c_scl(i, 0);
}

static void opd_i2c_stop(struct opd_i2c *i)
{
	opd_i2c_sda(i, 0);
	opd_i2c_scl(i, 1);
	opd_i2c_sda(i, 1);
}

static int opd_i2c_write_byte(struct opd_i2c *i, u8 b)
{
	int bit, ack;

	for (bit = 7; bit >= 0; bit--) {
		opd_i2c_sda(i, (b >> bit) & 1);
		opd_i2c_scl(i, 1);
		opd_i2c_scl(i, 0);
	}

	opd_i2c_sda(i, 1);
	opd_i2c_scl(i, 1);
	ack = opd_i2c_sda_get(i);
	opd_i2c_scl(i, 0);
	return ack ? -EIO : 0;
}

static u8 opd_i2c_read_byte(struct opd_i2c *i, bool nack)
{
	u8 b = 0;
	int bit;

	opd_i2c_sda(i, 1);
	for (bit = 7; bit >= 0; bit--) {
		opd_i2c_scl(i, 1);
		if (opd_i2c_sda_get(i))
			b |= BIT(bit);
		opd_i2c_scl(i, 0);
	}

	/* ACK (drive low) for all but the last byte */
	opd_i2c_sda(i, nack ? 1 : 0);
	opd_i2c_scl(i, 1);
	opd_i2c_scl(i, 0);
	opd_i2c_sda(i, 1);
	return b;
}

static int opd_i2c_read(struct opd_i2c *i, u8 reg, void *buf, int len)
{
	u8 *p = buf;
	int ret = 0;
	int n;

	mutex_lock(&i->lock);
	if (!i->ready) {
		ret = -ENODEV;
		goto out;
	}

	opd_i2c_start(i);
	if (opd_i2c_write_byte(i, i->addr << 1)) {
		ret = -EIO;
		goto stop;
	}
	if (opd_i2c_write_byte(i, reg)) {
		ret = -EIO;
		goto stop;
	}
	opd_i2c_start(i);
	if (opd_i2c_write_byte(i, (i->addr << 1) | 1)) {
		ret = -EIO;
		goto stop;
	}
	for (n = 0; n < len; n++)
		p[n] = opd_i2c_read_byte(i, n == len - 1);

stop:
	opd_i2c_stop(i);
out:
	mutex_unlock(&i->lock);
	return ret;
}

static int opd_i2c_write_reg(struct opd_i2c *i, u8 reg, u8 val)
{
	int ret = 0;

	mutex_lock(&i->lock);
	if (!i->ready) {
		ret = -ENODEV;
		goto out;
	}

	opd_i2c_start(i);
	if (opd_i2c_write_byte(i, i->addr << 1))
		ret = -EIO;
	else if (opd_i2c_write_byte(i, reg))
		ret = -EIO;
	else if (opd_i2c_write_byte(i, val))
		ret = -EIO;
	opd_i2c_stop(i);
out:
	mutex_unlock(&i->lock);
	return ret;
}

static int opd_i2c_gpio_init(struct opd_i2c *i)
{
	int ret;

	ret = gpio_request(i->scl, "opd-i2c-scl");
	if (ret)
		return ret;
	ret = gpio_request(i->sda, "opd-i2c-sda");
	if (ret)
		goto err_scl;

	opd_bb_pull_up(i->scl);
	opd_bb_pull_up(i->sda);

	gpio_direction_output(i->scl, 1);
	gpio_direction_input(i->sda);
	mutex_init(&i->lock);
	i->ready = true;
	return 0;

err_scl:
	gpio_free(i->scl);
	return ret;
}

static void opd_i2c_gpio_exit(struct opd_i2c *i)
{
	if (!i->ready)
		return;
	i->ready = false;
	gpio_direction_input(i->sda);
	gpio_direction_input(i->scl);
	gpio_free(i->sda);
	gpio_free(i->scl);
}

/* ------------------------------------------------------------------ */
/* BMI3xy accelerometer / gyroscope                                    */

#define BMI3_REG_CHIP_ID	0x00
#define BMI3_REG_STATUS		0x02
#define BMI3_REG_ACC_X		0x03
#define BMI3_REG_GYRO_X		0x06
#define BMI3_REG_TEMP		0x09
#define BMI3_REG_ACC_CONF	0x20
#define BMI3_REG_GYRO_CONF	0x21
#define BMI3_REG_CMD		0x7e

#define BMI3_CHIP_ID_BMI323	0x43
#define BMI3_CHIP_ID_VARIANT	0x41	/* fitted part reports this */
#define BMI3_STATUS_POR		BIT(0)

/* ACC_CONF / GYRO_CONF: mode [14:12], scale [6:4], ODR [3:0] */
#define BMI3_CONF_MODE_HIGHPERF	(0x07 << 12)
#define BMI3_CONF_ODR_100HZ	8	/* ODR index 7 + 1 */
#define BMI3_CONF_SCALE_2G	(0x00 << 4)	/* accel +-2 g, gyro +-125 dps */

struct opd_bmi {
	struct opd_spi *spi;
	bool present;
};

static int opd_bmi_read_word(struct opd_bmi *b, u8 reg, s16 *val)
{
	u8 buf[2];
	int ret;

	ret = opd_spi_read(b->spi, reg, buf, sizeof(buf));
	if (ret)
		return ret;
	*val = (s16)(buf[0] | (buf[1] << 8));
	return 0;
}

static int opd_bmi_read_raw(struct iio_dev *indio_dev,
			    struct iio_chan_spec const *chan,
			    int *val, int *val2, long mask)
{
	struct opd_bmi *b = iio_priv(indio_dev);
	u8 reg;
	s16 raw;
	int ret;

	switch (mask) {
	case IIO_CHAN_INFO_RAW:
		switch (chan->type) {
		case IIO_ACCEL:
			reg = BMI3_REG_ACC_X + chan->channel;
			break;
		case IIO_ANGL_VEL:
			reg = BMI3_REG_GYRO_X + chan->channel;
			break;
		case IIO_TEMP:
			reg = BMI3_REG_TEMP;
			break;
		default:
			return -EINVAL;
		}
		if (!b->present)
			return -ENODEV;
		ret = opd_bmi_read_word(b, reg, &raw);
		if (ret)
			return ret;
		*val = raw;
		return IIO_VAL_INT;

	case IIO_CHAN_INFO_SCALE:
		switch (chan->type) {
		case IIO_ACCEL:
			*val = 0;
			*val2 = 598;	/* +-2 g: 598 u m/s^2 per LSB */
			return IIO_VAL_INT_PLUS_MICRO;
		case IIO_ANGL_VEL:
			*val = 0;
			*val2 = 66;	/* +-125 dps: 66 u rad/s per LSB */
			return IIO_VAL_INT_PLUS_MICRO;
		case IIO_TEMP:
			*val = 0;
			*val2 = 1953125;	/* 1/512 degC per LSB */
			return IIO_VAL_INT_PLUS_NANO;
		default:
			return -EINVAL;
		}

	case IIO_CHAN_INFO_OFFSET:
		if (chan->type != IIO_TEMP)
			return -EINVAL;
		*val = 11776;	/* 23 degC * 512 */
		return IIO_VAL_INT;

	default:
		return -EINVAL;
	}
}

#define OPD_BMI_AXIS(_type, _axis, _idx)				\
	{							\
		.type = (_type),				\
		.modified = 1,					\
		.channel2 = IIO_MOD_##_axis,			\
		.info_mask_separate = BIT(IIO_CHAN_INFO_RAW) |	\
				      BIT(IIO_CHAN_INFO_SCALE),	\
		.channel = (_idx),				\
	}

static const struct iio_chan_spec opd_bmi_channels[] = {
	OPD_BMI_AXIS(IIO_ACCEL, X, 0),
	OPD_BMI_AXIS(IIO_ACCEL, Y, 1),
	OPD_BMI_AXIS(IIO_ACCEL, Z, 2),
	OPD_BMI_AXIS(IIO_ANGL_VEL, X, 0),
	OPD_BMI_AXIS(IIO_ANGL_VEL, Y, 1),
	OPD_BMI_AXIS(IIO_ANGL_VEL, Z, 2),
	{
		.type = IIO_TEMP,
		.info_mask_separate = BIT(IIO_CHAN_INFO_RAW) |
				      BIT(IIO_CHAN_INFO_SCALE) |
				      BIT(IIO_CHAN_INFO_OFFSET),
	},
};

static const struct iio_info opd_bmi_info = {
	.read_raw = opd_bmi_read_raw,
};

static int opd_bmi_probe(struct opd_spi *spi, struct device *parent,
			 struct iio_dev **out)
{
	struct opd_bmi *b;
	struct iio_dev *indio;
	s16 id;
	u8 status;
	int ret;

	/* Soft reset, then wait for the part to come back. */
	ret = opd_spi_write16(spi, BMI3_REG_CMD, 0xdeaf);
	if (ret)
		return ret;
	usleep_range(1500, 3000);

	/* A dummy read is required to select the SPI protocol after reset. */
	opd_spi_read(spi, BMI3_REG_CHIP_ID, &status, 1);

	ret = opd_spi_read(spi, BMI3_REG_STATUS, &status, 1);
	if (ret)
		return ret;

	ret = opd_spi_read(spi, BMI3_REG_CHIP_ID, &status, 1);
	if (ret)
		return ret;

	id = status;
	if (id != BMI3_CHIP_ID_BMI323 && id != BMI3_CHIP_ID_VARIANT)
		dev_info(parent, "bmi3xy: unexpected chip id 0x%02x\n", id);
	else
		dev_info(parent, "bmi3xy: chip id 0x%02x\n", id);

	/* Continuous high-performance mode, 100 Hz, widest range. */
	ret = opd_spi_write16(spi, BMI3_REG_ACC_CONF,
			      BMI3_CONF_MODE_HIGHPERF | BMI3_CONF_ODR_100HZ |
			      BMI3_CONF_SCALE_2G);
	if (ret)
		return ret;
	ret = opd_spi_write16(spi, BMI3_REG_GYRO_CONF,
			      BMI3_CONF_MODE_HIGHPERF | BMI3_CONF_ODR_100HZ |
			      BMI3_CONF_SCALE_2G);
	if (ret)
		return ret;
	usleep_range(5000, 8000);

	indio = iio_device_alloc(parent, sizeof(*b));
	if (!indio)
		return -ENOMEM;

	b = iio_priv(indio);
	b->spi = spi;
	b->present = true;

	indio->name = "bmi3xy";
	indio->info = &opd_bmi_info;
	indio->modes = INDIO_DIRECT_MODE;
	indio->channels = opd_bmi_channels;
	indio->num_channels = ARRAY_SIZE(opd_bmi_channels);

	ret = iio_device_register(indio);
	if (ret) {
		iio_device_free(indio);
		return ret;
	}

	*out = indio;
	return 0;
}

/* ------------------------------------------------------------------ */
/* STK37660 ambient light / colour sensor                              */

#define STK_REG_STATE		0x00
#define STK_REG_ALSCTRL1	0x02
#define STK_REG_FLAG		0x10
#define STK_REG_DATA		0x13	/* F, R, G, B, C (16 bit BE each) */
#define STK_REG_PDT_ID		0x3e

#define STK_STATE_EN_ALS	BIT(1)
#define STK_FLAG_ALS_DR		BIT(7)
#define STK_PDT_ID		0x25

/*
 * GAIN_RGB x1, IT = 100 ms (ALSCTRL1 = 0x05): 28.4416 mLux per green LSB.
 */
#define STK_LUX_SCALE_MICRO	28442

struct opd_stk {
	struct opd_i2c *i2c;
	bool present;
};

static int opd_stk_read_data(struct opd_stk *s, u16 data[5])
{
	u8 buf[10];
	int ret, tries;

	for (tries = 0; tries < 25; tries++) {
		u8 flag;

		ret = opd_i2c_read(s->i2c, STK_REG_FLAG, &flag, 1);
		if (ret)
			return ret;
		if (flag & STK_FLAG_ALS_DR)
			break;
		msleep(10);
	}
	if (tries == 25)
		return -ETIMEDOUT;

	ret = opd_i2c_read(s->i2c, STK_REG_DATA, buf, sizeof(buf));
	if (ret)
		return ret;

	for (ret = 0; ret < 5; ret++)
		data[ret] = (buf[ret * 2] << 8) | buf[ret * 2 + 1];
	return 0;
}

static int opd_stk_read_raw(struct iio_dev *indio_dev,
			    struct iio_chan_spec const *chan,
			    int *val, int *val2, long mask)
{
	struct opd_stk *s = iio_priv(indio_dev);
	u16 data[5];
	int ret;

	switch (mask) {
	case IIO_CHAN_INFO_RAW:
		if (!s->present)
			return -ENODEV;
		ret = opd_stk_read_data(s, data);
		if (ret)
			return ret;
		switch (chan->channel2) {
		case IIO_MOD_LIGHT_RED:
			*val = data[1];
			break;
		case IIO_MOD_LIGHT_GREEN:
			*val = data[2];
			break;
		case IIO_MOD_LIGHT_BLUE:
			*val = data[3];
			break;
		case IIO_MOD_LIGHT_CLEAR:
			*val = data[4];
			break;
		default:
			/* IIO_LIGHT has no modifier: use the green channel */
			*val = data[2];
			break;
		}
		return IIO_VAL_INT;

	case IIO_CHAN_INFO_SCALE:
		if (chan->type != IIO_LIGHT)
			return -EINVAL;
		*val = 0;
		*val2 = STK_LUX_SCALE_MICRO;
		return IIO_VAL_INT_PLUS_MICRO;

	default:
		return -EINVAL;
	}
}

static const struct iio_chan_spec opd_stk_channels[] = {
	{
		.type = IIO_LIGHT,
		.info_mask_separate = BIT(IIO_CHAN_INFO_RAW) |
				      BIT(IIO_CHAN_INFO_SCALE),
	},
	{
		.type = IIO_INTENSITY,
		.modified = 1,
		.channel2 = IIO_MOD_LIGHT_RED,
		.info_mask_separate = BIT(IIO_CHAN_INFO_RAW),
		.channel = 1,
	},
	{
		.type = IIO_INTENSITY,
		.modified = 1,
		.channel2 = IIO_MOD_LIGHT_GREEN,
		.info_mask_separate = BIT(IIO_CHAN_INFO_RAW),
		.channel = 2,
	},
	{
		.type = IIO_INTENSITY,
		.modified = 1,
		.channel2 = IIO_MOD_LIGHT_BLUE,
		.info_mask_separate = BIT(IIO_CHAN_INFO_RAW),
		.channel = 3,
	},
	{
		.type = IIO_INTENSITY,
		.modified = 1,
		.channel2 = IIO_MOD_LIGHT_CLEAR,
		.info_mask_separate = BIT(IIO_CHAN_INFO_RAW),
		.channel = 4,
	},
};

static const struct iio_info opd_stk_info = {
	.read_raw = opd_stk_read_raw,
};

static int opd_stk_probe(struct opd_i2c *i2c, struct device *parent,
			 struct iio_dev **out)
{
	struct opd_stk *s;
	struct iio_dev *indio;
	u8 id;
	int ret;

	ret = opd_i2c_read(i2c, STK_REG_PDT_ID, &id, 1);
	if (ret)
		return ret;
	if (id != STK_PDT_ID) {
		dev_info(parent, "stk37660: unexpected product id 0x%02x\n", id);
		return -ENODEV;
	}

	/* Disable, configure x1 gain / 100 ms integration, then enable ALS. */
	ret = opd_i2c_write_reg(i2c, STK_REG_STATE, 0x00);
	if (ret)
		return ret;
	ret = opd_i2c_write_reg(i2c, STK_REG_ALSCTRL1, 0x05);
	if (ret)
		return ret;
	ret = opd_i2c_write_reg(i2c, STK_REG_STATE, STK_STATE_EN_ALS);
	if (ret)
		return ret;

	indio = iio_device_alloc(parent, sizeof(*s));
	if (!indio)
		return -ENOMEM;

	s = iio_priv(indio);
	s->i2c = i2c;
	s->present = true;

	indio->name = "stk37660";
	indio->info = &opd_stk_info;
	indio->modes = INDIO_DIRECT_MODE;
	indio->channels = opd_stk_channels;
	indio->num_channels = ARRAY_SIZE(opd_stk_channels);

	ret = iio_device_register(indio);
	if (ret) {
		iio_device_free(indio);
		return ret;
	}

	*out = indio;
	return 0;
}

/* ------------------------------------------------------------------ */
/* MXG4300 magnetometer                                                */
/*
 * Haechitech MXG4300 electronic compass, SCP I2C0 pins 165/166, address 0x0c.
 *
 * The vendor ships no public datasheet; this register map comes from the
 * oplus_mxg4300 driver in the SCP firmware (scp.elf) and was confirmed on the
 * board with the bit-bang probe:
 *
 *   0x00        status, bit0 = data ready, bit1 = data overrun
 *   0x01..0x06  X/Y/Z, 16-bit big-endian two's complement, 0.15 uT/LSB
 *   0x07..0x08  extra word (always 0 so far), read with the sample like the
 *               vendor does and discard
 *   0x10        control: bit6 always set, OPMODE in the remaining bits.
 *               0x40 power-down, 0x41 single, 0x42/0x44/0x46/0x48/0x4c/0x4e
 *               continuous (5/10/20/50/100/200 Hz), 0x4a self-test
 *   0x11        vendor init writes 1 here (self-clearing)
 *   0x50        chip id, first byte 0x43
 *   0x53        three Fuse-ROM trim bytes (unused; raw output is calibrated
 *               by the compass application)
 *
 * The part powers up in power-down mode and needs >= 100 us in power-down
 * before a mode change, which is why the init sequence below is spaced out.
 */
#define MXG_REG_STATUS		0x00
#define MXG_REG_DATA		0x01
#define MXG_REG_CTRL		0x10
#define MXG_REG_RESET		0x11
#define MXG_REG_CHIP_ID		0x50

#define MXG_CHIP_ID		0x43
#define MXG_STATUS_DRDY		BIT(0)

#define MXG_CTRL_POWERDOWN	0x40
#define MXG_CTRL_CONT_20HZ	0x46	/* continuous, OPMODE field 3 */

#define MXG_MAG_SCALE_MICRO	1500	/* 0.15 uT/LSB = 1.5e-3 G */

struct opd_mag {
	struct opd_i2c *i2c;
	bool present;
};

static s16 opd_mag_be16(const u8 *p)
{
	return (s16)((p[0] << 8) | p[1]);
}

static int opd_mag_read_data(struct opd_mag *m, s16 data[3])
{
	u8 buf[8];
	int ret;

	/* One burst like the vendor driver: status/DRDY is implicit in
	 * continuous mode, and reading all eight bytes keeps the sample
	 * coherent.
	 */
	ret = opd_i2c_read(m->i2c, MXG_REG_DATA, buf, sizeof(buf));
	if (ret)
		return ret;

	data[0] = opd_mag_be16(&buf[0]);
	data[1] = opd_mag_be16(&buf[2]);
	data[2] = opd_mag_be16(&buf[4]);
	return 0;
}

static int opd_mag_read_raw(struct iio_dev *indio_dev,
			    struct iio_chan_spec const *chan,
			    int *val, int *val2, long mask)
{
	struct opd_mag *m = iio_priv(indio_dev);
	s16 data[3];
	int ret;

	switch (mask) {
	case IIO_CHAN_INFO_RAW:
		if (!m->present)
			return -ENODEV;
		ret = opd_mag_read_data(m, data);
		if (ret)
			return ret;
		switch (chan->channel2) {
		case IIO_MOD_X:
			*val = data[0];
			break;
		case IIO_MOD_Y:
			*val = data[1];
			break;
		case IIO_MOD_Z:
			*val = data[2];
			break;
		default:
			return -EINVAL;
		}
		return IIO_VAL_INT;

	case IIO_CHAN_INFO_SCALE:
		*val = 0;
		*val2 = MXG_MAG_SCALE_MICRO;
		return IIO_VAL_INT_PLUS_MICRO;

	default:
		return -EINVAL;
	}
}

#define OPD_MAG_CHANNEL(_axis, _idx)					\
	{								\
		.type = IIO_MAGN,					\
		.modified = 1,						\
		.channel2 = IIO_MOD_##_axis,				\
		.channel = _idx,					\
		.info_mask_separate = BIT(IIO_CHAN_INFO_RAW) |		\
				      BIT(IIO_CHAN_INFO_SCALE),		\
	}

static const struct iio_chan_spec opd_mag_channels[] = {
	OPD_MAG_CHANNEL(X, 0),
	OPD_MAG_CHANNEL(Y, 1),
	OPD_MAG_CHANNEL(Z, 2),
};

static const struct iio_info opd_mag_info = {
	.read_raw = opd_mag_read_raw,
};

static int opd_mag_probe(struct opd_i2c *i2c, struct device *parent,
			 struct iio_dev **out)
{
	struct opd_mag *m;
	struct iio_dev *indio;
	u8 id[2];
	int ret, i;

	ret = opd_i2c_read(i2c, MXG_REG_CHIP_ID, id, sizeof(id));
	if (ret)
		return ret;
	if (id[0] != MXG_CHIP_ID) {
		dev_info(parent, "mxg4300: unexpected chip id 0x%02x%02x\n",
			 id[1], id[0]);
		return -ENODEV;
	}

	dev_info(parent, "mxg4300: chip id 0x%02x%02x\n", id[1], id[0]);

	/* Same order as the vendor SCP driver: self-clearing reset, back to
	 * power-down, then a continuous mode.  Mode changes need the part to
	 * sit in power-down for at least 100 us.
	 */
	ret = opd_i2c_write_reg(i2c, MXG_REG_RESET, 0x01);
	if (ret)
		return ret;
	usleep_range(1000, 2000);

	ret = opd_i2c_write_reg(i2c, MXG_REG_CTRL, MXG_CTRL_POWERDOWN);
	if (ret)
		return ret;
	udelay(200);

	ret = opd_i2c_write_reg(i2c, MXG_REG_CTRL, MXG_CTRL_CONT_20HZ);
	if (ret)
		return ret;

	/* Wait for the first completed conversion before exposing the IIO
	 * device, so the first read is never a stale zero sample.
	 */
	for (i = 0; i < 5; i++) {
		u8 status;

		usleep_range(2000, 3000);
		ret = opd_i2c_read(i2c, MXG_REG_STATUS, &status, 1);
		if (ret)
			return ret;
		if (status & MXG_STATUS_DRDY)
			break;
	}
	if (i == 5)
		return -ETIMEDOUT;

	indio = iio_device_alloc(parent, sizeof(*m));
	if (!indio)
		return -ENOMEM;

	m = iio_priv(indio);
	m->i2c = i2c;
	m->present = true;

	indio->name = "mxg4300";
	indio->info = &opd_mag_info;
	indio->modes = INDIO_DIRECT_MODE;
	indio->channels = opd_mag_channels;
	indio->num_channels = ARRAY_SIZE(opd_mag_channels);

	ret = iio_device_register(indio);
	if (ret) {
		iio_device_free(indio);
		return ret;
	}

	*out = indio;
	return 0;
}

/*
 * The vendor wires the hall switch to pinctrl pin 1 (global GPIO 513) as an
 * active-low input: a magnet (closed cover) pulls it low.  The Android stack
 * routes it through sensorhub; mainline just exposes it as SW_LID so logind or
 * a small daemon can turn the panel on and off.
 */

struct opd_hall {
	int gpio;
	int irq;
	struct input_dev *input;
	struct mutex lock;
	bool closed;
};

static bool opd_hall_closed(int gpio)
{
	/* active low: magnet present -> line low -> lid closed */
	return gpio_get_value(gpio) == 0;
}

static irqreturn_t opd_hall_irq(int irq, void *data)
{
	struct opd_hall *h = data;
	bool closed;

	mutex_lock(&h->lock);
	closed = opd_hall_closed(h->gpio);
	if (closed != h->closed) {
		h->closed = closed;
		input_report_switch(h->input, SW_LID, closed);
		input_sync(h->input);
	}
	mutex_unlock(&h->lock);

	return IRQ_HANDLED;
}

static int opd_hall_probe(struct device *parent, struct opd_hall **out)
{
	struct opd_hall *h;
	int ret;

	h = devm_kzalloc(parent, sizeof(*h), GFP_KERNEL);
	if (!h)
		return -ENOMEM;

	h->gpio = hall_gpio;
	mutex_init(&h->lock);

	ret = gpio_request(h->gpio, "opd-hall");
	if (ret)
		return ret;

	opd_bb_pull_up(h->gpio);
	gpio_direction_input(h->gpio);

	h->input = devm_input_allocate_device(parent);
	if (!h->input) {
		ret = -ENOMEM;
		goto err_gpio;
	}
	h->input->name = "opd-hall";
	h->input->phys = "opd-hall/input0";
	h->input->id.bustype = BUS_HOST;
	__set_bit(EV_SW, h->input->evbit);
	__set_bit(SW_LID, h->input->swbit);

	h->closed = opd_hall_closed(h->gpio);
	input_report_switch(h->input, SW_LID, h->closed);
	input_sync(h->input);

	ret = input_register_device(h->input);
	if (ret)
		goto err_gpio;

	h->irq = gpio_to_irq(h->gpio);
	if (h->irq < 0) {
		ret = h->irq;
		goto err_input;
	}

	ret = request_threaded_irq(h->irq, NULL, opd_hall_irq,
				   IRQF_TRIGGER_FALLING | IRQF_TRIGGER_RISING |
				   IRQF_ONESHOT, "opd-hall", h);
	if (ret)
		goto err_input;

	dev_info(parent, "hall: GPIO %d, lid %s\n", h->gpio,
		 h->closed ? "closed" : "open");
	*out = h;
	return 0;

err_input:
	input_unregister_device(h->input);
	h->input = NULL;
err_gpio:
	gpio_free(h->gpio);
	return ret;
}

static void opd_hall_remove(struct opd_hall *h)
{
	if (!h)
		return;
	free_irq(h->irq, h);
	input_unregister_device(h->input);
	gpio_free(h->gpio);
}

/* ------------------------------------------------------------------ */
/* Module glue                                                         */

static struct opd_spi opd_spi_bus;
static struct opd_i2c opd_i2c_bus;
static struct opd_i2c opd_mag_i2c_bus;
static struct platform_device *opd_pdev;
static struct iio_dev *opd_bmi_indio;
static struct iio_dev *opd_stk_indio;
static struct iio_dev *opd_mag_indio;
static struct opd_hall *opd_hall;

static int opd_sensors_probe(struct platform_device *pdev)
{
	int ret;

	/* GPIOs first: the BMI probe needs a working bus and a live part. */
	ret = opd_spi_gpio_init(&opd_spi_bus);
	if (ret) {
		dev_err(&pdev->dev, "SPI GPIO setup failed: %d\n", ret);
		return ret;
	}

	ret = opd_bmi_probe(&opd_spi_bus, &pdev->dev, &opd_bmi_indio);
	if (ret) {
		dev_err(&pdev->dev, "BMI3xy probe failed: %d\n", ret);
		opd_spi_gpio_exit(&opd_spi_bus);
		return ret;
	}

	ret = opd_i2c_gpio_init(&opd_i2c_bus);
	if (ret) {
		dev_err(&pdev->dev, "ALS I2C GPIO setup failed: %d\n", ret);
		iio_device_unregister(opd_bmi_indio);
		iio_device_free(opd_bmi_indio);
		opd_spi_gpio_exit(&opd_spi_bus);
		return ret;
	}

	ret = opd_stk_probe(&opd_i2c_bus, &pdev->dev, &opd_stk_indio);
	if (ret) {
		/* The ALS is a separate part; keep the IMU usable if it is absent. */
		dev_warn(&pdev->dev, "STK37660 probe failed: %d (IMU stays up)\n",
			 ret);
		opd_i2c_gpio_exit(&opd_i2c_bus);
		opd_stk_indio = NULL;
	}

	ret = opd_hall_probe(&pdev->dev, &opd_hall);
	if (ret) {
		dev_warn(&pdev->dev, "hall probe failed: %d (no lid switch)\n",
			 ret);
		opd_hall = NULL;
	}

	ret = opd_i2c_gpio_init(&opd_mag_i2c_bus);
	if (ret) {
		dev_warn(&pdev->dev, "magnetometer I2C GPIO setup failed: %d\n",
			 ret);
		return 0;
	}

	ret = opd_mag_probe(&opd_mag_i2c_bus, &pdev->dev, &opd_mag_indio);
	if (ret) {
		/* The compass is a separate part; the rest stays usable. */
		dev_warn(&pdev->dev, "MXG4300 probe failed: %d (no compass)\n",
			 ret);
		opd_i2c_gpio_exit(&opd_mag_i2c_bus);
		opd_mag_indio = NULL;
	}

	return 0;
}

static void opd_sensors_remove(struct platform_device *pdev)
{
	opd_hall_remove(opd_hall);
	opd_hall = NULL;
	if (opd_mag_indio) {
		iio_device_unregister(opd_mag_indio);
		iio_device_free(opd_mag_indio);
	}
	opd_i2c_gpio_exit(&opd_mag_i2c_bus);
	if (opd_stk_indio) {
		iio_device_unregister(opd_stk_indio);
		iio_device_free(opd_stk_indio);
	}
	opd_i2c_gpio_exit(&opd_i2c_bus);
	if (opd_bmi_indio) {
		iio_device_unregister(opd_bmi_indio);
		iio_device_free(opd_bmi_indio);
	}
	opd_spi_gpio_exit(&opd_spi_bus);
}

static const struct platform_device_id opd_sensors_ids[] = {
	{ .name = "opd-sensors" },
	{ }
};
MODULE_DEVICE_TABLE(platform, opd_sensors_ids);

static struct platform_driver opd_sensors_driver = {
	.probe = opd_sensors_probe,
	.remove = opd_sensors_remove,
	.id_table = opd_sensors_ids,
	.driver = {
		.name = "opd-sensors",
	},
};

static int __init opd_sensors_init(void)
{
	int ret;

	opd_spi_bus.ck = spi_ck;
	opd_spi_bus.cs = spi_cs;
	opd_spi_bus.mi = spi_mi;
	opd_spi_bus.mo = spi_mo;
	opd_i2c_bus.scl = als_scl;
	opd_i2c_bus.sda = als_sda;
	opd_i2c_bus.addr = als_addr;
	opd_mag_i2c_bus.scl = mag_scl;
	opd_mag_i2c_bus.sda = mag_sda;
	opd_mag_i2c_bus.addr = mag_addr;

	ret = platform_driver_register(&opd_sensors_driver);
	if (ret)
		return ret;

	opd_pdev = platform_device_register_simple("opd-sensors", -1, NULL, 0);
	if (IS_ERR(opd_pdev)) {
		ret = PTR_ERR(opd_pdev);
		platform_driver_unregister(&opd_sensors_driver);
		return ret;
	}

	return 0;
}

static void __exit opd_sensors_exit(void)
{
	platform_device_unregister(opd_pdev);
	platform_driver_unregister(&opd_sensors_driver);
}

module_init(opd_sensors_init);
module_exit(opd_sensors_exit);

MODULE_LICENSE("GPL");
MODULE_DESCRIPTION("OPD2407 BMI3xy + STK37660 IIO sensors (SCP pin bit-bang)");
MODULE_AUTHOR("OPD2407 port");
