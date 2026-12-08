// SPDX-License-Identifier: GPL-2.0-only
/*
 * OnePlus Pad (OPD2407) "dunhuang" flash LED.
 *
 * The module is a single white LED behind a PWM dimmer:
 *
 *   GPIO16  ENF   low = torch path, high = flash path
 *   GPIO120 ENM   GPIO high selects the mode, PWM function drives the LED
 *   PWM1          duty cycle is the current
 *
 * The vendor driver programs the PWM block directly.  This one uses the
 * generic PWM API (pwm-mediatek) and the LED flash class, so the LED shows
 * up as a normal torch/flash device and camera stacks can find it through
 * the V4L2 flash controls.
 *
 * Current mapping (same tables as the vendor driver):
 *   torch  24 mA .. 120 mA, 1 mA step
 *   flash  28 mA .. 1180 mA, 12 mA step
 *   duty = level * 10 per mille, level = (current - min) / step
 */

#include <linux/delay.h>
#include <linux/gpio/consumer.h>
#include <linux/hrtimer.h>
#include <linux/ktime.h>
#include <linux/led-class-flash.h>
#include <linux/minmax.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/of.h>
#include <linux/pinctrl/consumer.h>
#include <linux/platform_device.h>
#include <linux/pwm.h>
#include <linux/slab.h>
#include <linux/workqueue.h>

#include <media/v4l2-flash-led-class.h>

#define OPD_FLASH_NAME			"opd-flash"

#define OPD_TORCH_MIN_UA		24000
#define OPD_TORCH_MAX_UA		120000
#define OPD_TORCH_STEP_UA		1000
#define OPD_FLASH_MIN_UA		28000
#define OPD_FLASH_MAX_UA		1180000
#define OPD_FLASH_STEP_UA		12000

/*
 * The PWM counter on this board ticks at 32.768 kHz whatever clock the
 * mainline driver selects, so a 1000-tick period would only give 32 Hz and
 * a visibly flickering torch.  Asking for 100 ticks (the driver converts the
 * period with the 26 MHz clock it believes in) makes the hardware run at
 * about 327 Hz, above flicker fusion, while still giving 1 % dimming steps.
 */
#define OPD_PWM_PERIOD_NS		3846
static unsigned int period_ns = OPD_PWM_PERIOD_NS;
module_param(period_ns, uint, 0644);
MODULE_PARM_DESC(period_ns, "PWM period in ns (default 3846, ~331 Hz on hardware)");
#define OPD_PWM_FULL_PERMILLE		1000

#define OPD_TIMEOUT_DEFAULT_MS		700
#define OPD_TIMEOUT_MAX_MS		1000

struct opd_flash {
	struct device *dev;
	struct pwm_device *pwm;
	struct pinctrl *pinctrl;
	struct pinctrl_state *st_default;
	struct pinctrl_state *st_pwm;
	struct gpio_desc *gpio_enf;
	struct gpio_desc *gpio_enm;
	struct led_classdev_flash fled;
	struct v4l2_flash *v4l2_flash;
	struct mutex lock;
	struct hrtimer timer;
	struct work_struct work;
	bool on;
	unsigned int timeout_ms;
};

static struct opd_flash *opd_flash_from_led(struct led_classdev *led)
{
	struct led_classdev_flash *fled =
		container_of(led, struct led_classdev_flash, led_cdev);

	return container_of(fled, struct opd_flash, fled);
}

static int opd_pwm_duty(struct opd_flash *flash, unsigned int permille)
{
	struct pwm_state state;

	pwm_init_state(flash->pwm, &state);
	state.period = period_ns ? period_ns : OPD_PWM_PERIOD_NS;
	if (!permille) {
		state.enabled = false;
		return pwm_apply_might_sleep(flash->pwm, &state);
	}

	state.duty_cycle = DIV_ROUND_CLOSEST_ULL(state.period * permille,
						 OPD_PWM_FULL_PERMILLE);
	state.enabled = true;
	return pwm_apply_might_sleep(flash->pwm, &state);
}

static int opd_hw_off(struct opd_flash *flash)
{
	int ret;

	flash->on = false;
	gpiod_set_value_cansleep(flash->gpio_enf, 0);
	gpiod_set_value_cansleep(flash->gpio_enm, 0);
	ret = pinctrl_select_state(flash->pinctrl, flash->st_default);
	if (!ret)
		ret = opd_pwm_duty(flash, 0);
	return ret;
}

static int opd_torch_on(struct opd_flash *flash, unsigned int level)
{
	unsigned int permille;
	int ret;

	permille = min(level, 100U) * 10;

	/* Torch: ENF low, ENM high, then move the pin to the PWM function. */
	ret = pinctrl_select_state(flash->pinctrl, flash->st_default);
	if (ret)
		return ret;
	gpiod_set_value_cansleep(flash->gpio_enf, 0);
	gpiod_set_value_cansleep(flash->gpio_enm, 1);
	msleep(5);
	ret = pinctrl_select_state(flash->pinctrl, flash->st_pwm);
	if (ret)
		return ret;
	ret = opd_pwm_duty(flash, permille);
	if (ret)
		return ret;

	flash->on = true;
	return 0;
}

static int opd_flash_on(struct opd_flash *flash, unsigned int level)
{
	unsigned int permille = min(level, 100U) * 10;
	int ret;

	/* Flash: ENF high selects the full-current path. */
	ret = pinctrl_select_state(flash->pinctrl, flash->st_default);
	if (ret)
		return ret;
	gpiod_set_value_cansleep(flash->gpio_enf, 1);
	ret = pinctrl_select_state(flash->pinctrl, flash->st_pwm);
	if (ret)
		return ret;
	ret = opd_pwm_duty(flash, permille);
	if (ret)
		return ret;

	flash->on = true;
	return 0;
}

static void opd_flash_work(struct work_struct *work)
{
	struct opd_flash *flash = container_of(work, struct opd_flash, work);

	/*
	 * Never wait for flash->lock here.  The brightness, strobe and remove
	 * paths hold that lock while calling cancel_work_sync(), so a blocking
	 * lock would make cancel_work_sync() wait for this work while this
	 * work waits for the lock.  If trylock fails, a setter already owns
	 * the hardware and will program the state the caller asked for; this
	 * expired timeout must not override it.
	 */
	if (!mutex_trylock(&flash->lock))
		return;

	if (flash->on)
		opd_hw_off(flash);

	mutex_unlock(&flash->lock);
}

static enum hrtimer_restart opd_flash_timer(struct hrtimer *timer)
{
	struct opd_flash *flash = container_of(timer, struct opd_flash, timer);

	schedule_work(&flash->work);
	return HRTIMER_NORESTART;
}

static void opd_flash_stop_timer(struct opd_flash *flash)
{
	if (hrtimer_active(&flash->timer))
		hrtimer_cancel(&flash->timer);
	cancel_work_sync(&flash->work);
}

static int opd_torch_brightness_set(struct led_classdev *led,
				    enum led_brightness brightness)
{
	struct opd_flash *flash = opd_flash_from_led(led);
	int ret = 0;

	mutex_lock(&flash->lock);
	opd_flash_stop_timer(flash);
	if (!brightness)
		ret = opd_hw_off(flash);
	else
		ret = opd_torch_on(flash, brightness - 1);
	mutex_unlock(&flash->lock);
	return ret;
}

/*
 * The core stores the requested microamperes in fled->brightness.val before
 * calling this op; the value is only used when a strobe is started, so there
 * is nothing to program here.
 */
static int opd_flash_brightness_set(struct led_classdev_flash *fled,
				    u32 brightness_ua)
{
	return 0;
}

static int opd_flash_strobe_set(struct led_classdev_flash *fled, bool state)
{
	struct opd_flash *flash =
		container_of(fled, struct opd_flash, fled);
	unsigned int level;
	int ret = 0;

	mutex_lock(&flash->lock);
	opd_flash_stop_timer(flash);

	if (!state) {
		ret = opd_hw_off(flash);
		goto out;
	}

	level = (fled->brightness.val - OPD_FLASH_MIN_UA) / OPD_FLASH_STEP_UA;
	ret = opd_flash_on(flash, level);
	if (ret)
		goto out;

	hrtimer_start(&flash->timer,
		      ms_to_ktime(flash->timeout_ms), HRTIMER_MODE_REL);
out:
	mutex_unlock(&flash->lock);
	return ret;
}

static int opd_flash_strobe_get(struct led_classdev_flash *fled, bool *state)
{
	struct opd_flash *flash =
		container_of(fled, struct opd_flash, fled);

	*state = READ_ONCE(flash->on);
	return 0;
}

static int opd_flash_timeout_set(struct led_classdev_flash *fled, u32 timeout_us)
{
	struct opd_flash *flash =
		container_of(fled, struct opd_flash, fled);

	flash->timeout_ms = clamp_val(timeout_us / 1000, 1U,
				      OPD_TIMEOUT_MAX_MS);
	return 0;
}

static int opd_flash_fault_get(struct led_classdev_flash *fled, u32 *fault)
{
	*fault = 0;
	return 0;
}

static const struct led_flash_ops opd_flash_ops = {
	.flash_brightness_set = opd_flash_brightness_set,
	.strobe_set = opd_flash_strobe_set,
	.strobe_get = opd_flash_strobe_get,
	.timeout_set = opd_flash_timeout_set,
	.fault_get = opd_flash_fault_get,
};

static const struct v4l2_flash_ops opd_v4l2_flash_ops;

static int opd_pinctrl_init(struct opd_flash *flash)
{
	struct pinctrl *pinctrl = devm_pinctrl_get(flash->dev);

	if (IS_ERR(pinctrl))
		return dev_err_probe(flash->dev, PTR_ERR(pinctrl),
				     "no pinctrl\n");

#define GET_STATE(_name, _field)						\
	do {								\
		flash->_field = pinctrl_lookup_state(pinctrl, _name);	\
		if (IS_ERR(flash->_field))				\
			return dev_err_probe(flash->dev,			\
					     PTR_ERR(flash->_field),	\
					     "missing pinctrl state %s\n", _name); \
	} while (0)

	GET_STATE("default", st_default);
	GET_STATE("pwm", st_pwm);
#undef GET_STATE

	flash->pinctrl = pinctrl;

	flash->gpio_enf = devm_gpiod_get_index(flash->dev, NULL, 0, GPIOD_OUT_LOW);
	if (IS_ERR(flash->gpio_enf))
		return dev_err_probe(flash->dev, PTR_ERR(flash->gpio_enf),
				     "no enf gpio\n");
	flash->gpio_enm = devm_gpiod_get_index(flash->dev, NULL, 1, GPIOD_OUT_LOW);
	if (IS_ERR(flash->gpio_enm))
		return dev_err_probe(flash->dev, PTR_ERR(flash->gpio_enm),
				     "no enm gpio\n");
	return 0;
}

static int opd_flash_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct led_classdev *led;
	struct v4l2_flash_config v4l2_config = {0};
	struct opd_flash *flash;
	int ret;

	flash = devm_kzalloc(dev, sizeof(*flash), GFP_KERNEL);
	if (!flash)
		return -ENOMEM;
	flash->dev = dev;
	mutex_init(&flash->lock);
	INIT_WORK(&flash->work, opd_flash_work);
	hrtimer_setup(&flash->timer, opd_flash_timer, CLOCK_MONOTONIC,
		      HRTIMER_MODE_REL);
	flash->timeout_ms = OPD_TIMEOUT_DEFAULT_MS;

	ret = opd_pinctrl_init(flash);
	if (ret)
		return ret;

	flash->pwm = devm_pwm_get(dev, NULL);
	if (IS_ERR(flash->pwm))
		return dev_err_probe(dev, PTR_ERR(flash->pwm), "no pwm\n");

	ret = pinctrl_select_state(flash->pinctrl, flash->st_default);
	if (ret)
		return dev_err_probe(dev, ret, "default pinctrl state\n");
	ret = opd_hw_off(flash);
	if (ret)
		return dev_err_probe(dev, ret, "cannot turn the LED off\n");

	led = &flash->fled.led_cdev;
	led->name = OPD_FLASH_NAME ":flash";
	led->max_brightness = 100;
	led->brightness_set_blocking = opd_torch_brightness_set;
	led->flags = LED_DEV_CAP_FLASH;
	flash->fled.ops = &opd_flash_ops;
	flash->fled.brightness.min = OPD_FLASH_MIN_UA;
	flash->fled.brightness.step = OPD_FLASH_STEP_UA;
	flash->fled.brightness.val = OPD_FLASH_MAX_UA;
	flash->fled.brightness.max = OPD_FLASH_MAX_UA;
	flash->fled.timeout.min = 1000;
	flash->fled.timeout.step = 1000;
	flash->fled.timeout.val = OPD_TIMEOUT_DEFAULT_MS * 1000;
	flash->fled.timeout.max = OPD_TIMEOUT_MAX_MS * 1000;

	ret = led_classdev_flash_register_ext(dev, &flash->fled, NULL);
	if (ret)
		return dev_err_probe(dev, ret, "cannot register the LED\n");

	v4l2_config.intensity.min = OPD_TORCH_MIN_UA;
	v4l2_config.intensity.step = OPD_TORCH_STEP_UA;
	v4l2_config.intensity.max = OPD_TORCH_MAX_UA;
	v4l2_config.intensity.val = OPD_TORCH_MAX_UA;
	strscpy(v4l2_config.dev_name, led->name, sizeof(v4l2_config.dev_name));
	flash->v4l2_flash = v4l2_flash_init(dev, of_fwnode_handle(dev->of_node),
					   &flash->fled, &opd_v4l2_flash_ops,
					   &v4l2_config);
	if (IS_ERR(flash->v4l2_flash)) {
		ret = PTR_ERR(flash->v4l2_flash);
		dev_warn(dev, "no V4L2 flash subdev (%d)\n", ret);
		flash->v4l2_flash = NULL;
	}

	platform_set_drvdata(pdev, flash);
	dev_info(dev, "dunhuang flash ready (torch %u-%u mA, flash %u-%u mA)\n",
		 OPD_TORCH_MIN_UA / 1000, OPD_TORCH_MAX_UA / 1000,
		 OPD_FLASH_MIN_UA / 1000, OPD_FLASH_MAX_UA / 1000);
	return 0;
}

static void opd_flash_remove(struct platform_device *pdev)
{
	struct opd_flash *flash = platform_get_drvdata(pdev);

	if (flash->v4l2_flash)
		v4l2_flash_release(flash->v4l2_flash);
	led_classdev_flash_unregister(&flash->fled);

	mutex_lock(&flash->lock);
	opd_flash_stop_timer(flash);
	opd_hw_off(flash);
	mutex_unlock(&flash->lock);
	hrtimer_cancel(&flash->timer);
}

static const struct of_device_id opd_flash_of_match[] = {
	{ .compatible = "oplus,flashlights-dunhuang" },
	{ }
};
MODULE_DEVICE_TABLE(of, opd_flash_of_match);

static struct platform_driver opd_flash_driver = {
	.probe = opd_flash_probe,
	.remove = opd_flash_remove,
	.driver = {
		.name = OPD_FLASH_NAME,
		.of_match_table = opd_flash_of_match,
	},
};
module_platform_driver(opd_flash_driver);

MODULE_DESCRIPTION("OPD2407 dunhuang PWM flash LED");
MODULE_LICENSE("GPL");
