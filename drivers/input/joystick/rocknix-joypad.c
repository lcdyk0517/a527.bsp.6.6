/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * ROCKNIX joypad driver
 *
 * Copyright (C) 2024 ROCKNIX (https://github.com/ROCKNIX)
 */

/*----------------------------------------------------------------------------*/
#include <linux/module.h>
#include <linux/input.h>
#include <linux/platform_device.h>
#include <linux/iio/consumer.h>
#include <linux/version.h>
#include <linux/gpio/consumer.h>
#include <linux/of.h>
#include <linux/math.h>
#include <linux/pwm.h>
#include <linux/slab.h>
#include <linux/string.h>
#include "rocknix-joypad.h"

/*----------------------------------------------------------------------------*/
#define DRV_NAME "rocknix-joypad"

/*----------------------------------------------------------------------------*/


/*----------------------------------------------------------------------------*/
#define	ADC_MAX_VOLTAGE		1800
#define	ADC_DATA_TUNING(x, p)	((x * p) / 100)
#define	ADC_TUNING_DEFAULT	180

struct bt_adc {
	/* axis name (e.g. "x", "ry", "z") */
	const char* axis;
	/* report value (mV) */
	int value;
	/* report type */
	int report_type;
	/* input device init value (mV) */
	int max, min;
	/* calibrated adc value */
	int cal;
	/*  adc scale value */
	int scale;
	/* invert report */
	bool invert;
	/* adc channel */
	int channel;
	/* adc data tuning value([percent), p = positive, n = negative */
	int tuning_p, tuning_n;
};

struct bt_gpio {
	/* GPIO Request label */
	const char *label;
	/* GPIO descriptor */
	struct gpio_desc *desc;
	/* report type */
	int report_type;
	/* report linux code */
	int linux_code;
	/* report value for EV_ABS buttons */
	s32 input_value;
	/* prev button value */
	bool old_value;
};

struct joypad {
	struct device *dev;
	struct input_dev *input;
	int poll_interval;

	/* report enable/disable */
	bool enable;

	/* analog mux & joystick control */
	struct iio_channel *adc_ch[SARADC_CH_NUM];

	/* adc input channel count */
	int chan_count;
	/* analog button */
	struct bt_adc *adcs;

	/* report interval (ms) */
	int bt_gpio_count;
	struct bt_gpio *gpios;

	/* button auto repeat */
	int auto_repeat;

	/* rumble pwm */
	struct pwm_device *pwm;
	struct pwm_state pwm_state;
	bool invert_rumble;
	u32 boost_weak;
	u32 boost_strong;

	/* report threshold (mV) */
	int bt_adc_fuzz, bt_adc_flat;
	/* adc read value scale */
	int bt_adc_scale;
	/* joystick deadzone control */
	int bt_adc_deadzone;

	struct mutex lock;

	/* Mode key forwarded from the LRADC keyboard input */
	bool mode_handler_registered;
};



/*----------------------------------------------------------------------------*/
static bool joypad_mode_filter(struct input_handle *handle,
			       unsigned int type, unsigned int code, int value)
{
	struct joypad *joypad = handle->private;

	if (type != EV_KEY || code != KEY_HOME)
		return false;

	if (joypad && joypad->input) {
		input_report_key(joypad->input, BTN_MODE, value);
		input_sync(joypad->input);
	}
	return true;
}

static int joypad_mode_connect(struct input_handler *handler,
			       struct input_dev *dev,
			       const struct input_device_id *id)
{
	struct joypad *joypad = handler->private;
	struct input_handle *handle;
	int error;

	if (!joypad || !dev->name || strcmp(dev->name, "sunxi-keyboard"))
		return -ENODEV;
	if (!test_bit(KEY_HOME, dev->keybit))
		return -ENODEV;

	handle = kzalloc(sizeof(*handle), GFP_KERNEL);
	if (!handle)
		return -ENOMEM;

	handle->private = joypad;
	handle->dev = dev;
	handle->handler = handler;
	handle->name = "rocknix-joypad-mode";

	error = input_register_handle(handle);
	if (error) {
		kfree(handle);
		return error;
	}

	error = input_open_device(handle);
	if (error) {
		input_unregister_handle(handle);
		kfree(handle);
		return error;
	}

	dev_info(joypad->dev, "mode key source: %s\n", dev->name);
	return 0;
}

static void joypad_mode_disconnect(struct input_handle *handle)
{
	input_close_device(handle);
	input_unregister_handle(handle);
	kfree(handle);
}

static const struct input_device_id joypad_mode_ids[] = {
	{ .driver_info = 1 },
	{ },
};

static struct input_handler joypad_mode_handler = {
	.filter = joypad_mode_filter,
	.connect = joypad_mode_connect,
	.disconnect = joypad_mode_disconnect,
	.name = "rocknix-joypad-mode",
	.id_table = joypad_mode_ids,
};

/*----------------------------------------------------------------------------*/
static int joypad_adc_read(struct joypad *joypad, struct bt_adc *adc)
{
	int value;

	if (iio_read_channel_processed(joypad->adc_ch[adc->channel], &value) < 0)
		return 0;

	value *= adc->scale;

	return value;
}

/*----------------------------------------------------------------------------*/
static void joypad_gpio_check(struct input_dev *input)
{
	struct joypad *joypad = input_get_drvdata(input);
	int nbtn, value;

	for (nbtn = 0; nbtn < joypad->bt_gpio_count; nbtn++) {
		struct bt_gpio *gpio = &joypad->gpios[nbtn];

		value = gpiod_get_value_cansleep(gpio->desc);
		if (value != gpio->old_value) {
			if (gpio->report_type == EV_ABS)
				input_event(input, EV_ABS, gpio->linux_code,
					    value ? gpio->input_value : 0);
			else
				input_event(input, gpio->report_type,
					    gpio->linux_code, value);
			gpio->old_value = value;
		}
	}
	input_sync(input);
}

/*----------------------------------------------------------------------------*/
static void joypad_adc_check(struct input_dev *input)
{
	struct joypad *joypad = input_get_drvdata(input);
	int nbtn;
	int mag;

	/* Assumes an even number of axes and that joystick axis pairs are sequential */
	/* e.g. left stick Y immediately follows left stick X */
	for (nbtn = 0; nbtn < joypad->chan_count; nbtn += 2) {
		struct bt_adc *adcx = &joypad->adcs[nbtn];
		struct bt_adc *adcy = &joypad->adcs[nbtn + 1];

		/* Read first joystick axis */
		adcx->value = joypad_adc_read(joypad, adcx);
		if (!adcx->value) {
			dev_dbg(joypad->dev, "saradc channels[%d]!\n", nbtn);
			continue;
		}
		adcx->value = adcx->value - adcx->cal;

		/* Read second joystick axis */
		adcy->value = joypad_adc_read(joypad, adcy);
		if (!adcy->value) {
			dev_dbg(joypad->dev, "saradc channels[%d]!\n", nbtn + 1);
			continue;
		}
		adcy->value = adcy->value - adcy->cal;

		/* Scaled Radial Deadzone */
		/* https://web.archive.org/web/20190129113357/http://www.third-helix.com/2013/04/12/doing-thumbstick-dead-zones-right.html */
		mag = int_sqrt((adcx->value * adcx->value) + (adcy->value * adcy->value));
		if (joypad->bt_adc_deadzone) {
			if (mag <= joypad->bt_adc_deadzone) {
				adcx->value = 0;
				adcy->value = 0;
			}
			else {
				/* Assumes adcx->max == -adcx->min == adcy->max == -adcy->min */
				/* Order of operations is critical to avoid integer overflow */
				adcx->value = (((adcx->max * adcx->value) / mag) * (mag - joypad->bt_adc_deadzone)) / (adcx->max - joypad->bt_adc_deadzone);
				adcy->value = (((adcy->max * adcy->value) / mag) * (mag - joypad->bt_adc_deadzone)) / (adcy->max - joypad->bt_adc_deadzone);
			}
		}

		/* adc data tuning */
		if (adcx->tuning_n && adcx->value < 0)
			adcx->value = ADC_DATA_TUNING(adcx->value, adcx->tuning_n);
		if (adcx->tuning_p && adcx->value > 0)
			adcx->value = ADC_DATA_TUNING(adcx->value, adcx->tuning_p);
		if (adcy->tuning_n && adcy->value < 0)
			adcy->value = ADC_DATA_TUNING(adcy->value, adcy->tuning_n);
		if (adcy->tuning_p && adcy->value > 0)
			adcy->value = ADC_DATA_TUNING(adcy->value, adcy->tuning_p);

		/* Clamp to [min, max] */
		adcx->value = adcx->value > adcx->max ? adcx->max : adcx->value;
		adcx->value = adcx->value < adcx->min ? adcx->min : adcx->value;
		adcy->value = adcy->value > adcy->max ? adcy->max : adcy->value;
		adcy->value = adcy->value < adcy->min ? adcy->min : adcy->value;

		input_report_abs(input,
			adcx->report_type,
			adcx->invert ? adcx->value * (-1) : adcx->value);
		input_report_abs(input,
			adcy->report_type,
			adcy->invert ? adcy->value * (-1) : adcy->value);
	}
	input_sync(input);
}

/*----------------------------------------------------------------------------*/
static void joypad_poll(struct input_dev *input)
{
	struct joypad *joypad = input_get_drvdata(input);

	if (joypad->enable) {
		joypad_adc_check(input);
		joypad_gpio_check(input);
	}
}

/*----------------------------------------------------------------------------*/
static int joypad_open(struct input_dev *input)
{
	struct joypad *joypad = input_get_drvdata(input);
	int nbtn;

	for (nbtn = 0; nbtn < joypad->bt_gpio_count; nbtn++) {
		struct bt_gpio *gpio = &joypad->gpios[nbtn];
		gpio->old_value = 0;
	}
	for (nbtn = 0; nbtn < joypad->chan_count; nbtn++) {
		struct bt_adc *adc = &joypad->adcs[nbtn];

		adc->value = joypad_adc_read(joypad, adc);
		if (!adc->value) {
			dev_dbg(joypad->dev, "saradc channels[%d]!\n", nbtn);
			continue;
		}
		adc->cal = adc->value;
		dev_info(joypad->dev, "adc[%d] adc->cal = %d\n", nbtn, adc->cal);
	}
	/* buttons status sync */
	joypad_adc_check(input);
	joypad_gpio_check(input);

	/* button report enable */
	mutex_lock(&joypad->lock);
	joypad->enable = true;
	mutex_unlock(&joypad->lock);

	dev_info(joypad->dev, "opened\n");
	return 0;
}

/*----------------------------------------------------------------------------*/
static void joypad_close(struct input_dev *input)
{
	struct joypad *joypad = input_get_drvdata(input);

	/* button report disable */
	mutex_lock(&joypad->lock);
	joypad->enable = false;
	mutex_unlock(&joypad->lock);

	dev_info(joypad->dev, "closed\n");
}

/*----------------------------------------------------------------------------*/
static int joypad_iochannel_setup(struct device *dev, struct joypad *joypad)
{
	enum iio_chan_type type;
	unsigned char cnt;
	const char *uname;
	int ret;

	for (cnt = 0; cnt < joypad->chan_count; cnt++) {

		ret = of_property_read_string_index(dev->of_node,
				"io-channel-names", cnt, &uname);
		if (ret < 0) {
			dev_err(dev, "invalid channel name index[%d]\n", cnt);
			return -EINVAL;
		}

		joypad->adc_ch[cnt] = devm_iio_channel_get(dev,
				uname);
		if (IS_ERR(joypad->adc_ch[cnt])) {
			dev_err(dev, "iio channel get error\n");
			return -EINVAL;
		}
		if (!joypad->adc_ch[cnt]->indio_dev)
			return -ENXIO;

		if (iio_get_channel_type(joypad->adc_ch[cnt], &type))
			return -EINVAL;

		if (type != IIO_VOLTAGE) {
			dev_err(dev, "Incompatible channel type %d\n", type);
			return -EINVAL;
		}
	}
	return ret;
}

/*----------------------------------------------------------------------------*/
void adc_setup_axis(struct device *dev, struct bt_adc *adc, const char* axis);

static int joypad_adc_setup(struct device *dev, struct joypad *joypad)
{
	int nbtn;
	const char* mapping_r_l[] = {"rx", "ry", "x", "y", "rz", "z"};
	const char* mapping_l_r[] = {"x", "y", "rx", "ry", "z", "rz"};
	const char** mapping;

	/* protect the arrays */
	if (joypad->chan_count > 6) {
		dev_err(dev, "io channel count(%d) error!", joypad->chan_count);
	};

	/* adc button struct init */
	joypad->adcs = devm_kzalloc(dev, joypad->chan_count *
				sizeof(struct bt_adc), GFP_KERNEL);
	if (!joypad->adcs) {
		dev_err(dev, "devm_kzmalloc error!");
		return -ENOMEM;
	}

	if (device_property_read_bool(dev, "abs-left-first")) {
		mapping = mapping_l_r;
	} else {
		mapping = mapping_r_l;
	}

	for (nbtn = 0; nbtn < joypad->chan_count; nbtn++) {
		struct bt_adc *adc = &joypad->adcs[nbtn];

		adc->scale = joypad->bt_adc_scale;

		adc->max = (ADC_MAX_VOLTAGE / 2);
		adc->min = (ADC_MAX_VOLTAGE / 2) * (-1);
		if (adc->scale) {
			adc->max *= adc->scale;
			adc->min *= adc->scale;
		}
		adc->channel = nbtn;
		adc->invert = false;

		adc_setup_axis(dev, adc, mapping[nbtn]);
	}
	return	0;
}

void adc_setup_axis(struct device *dev, struct bt_adc *adc, const char* axis)
{
	uint32_t invert;
	char buf[16];   /* "abs_ry-n-tuning" is 15 bytes, plus '\0' = 16 */

	adc->axis = axis;
	if (axis[0] == 'r') {
		switch (axis[1]) {
			case 'x': adc->report_type = ABS_RX; break;
			case 'y': adc->report_type = ABS_RY; break;
			default: adc->report_type = ABS_RZ; break;
		};
	} else {
		switch (axis[0]) {
			case 'x': adc->report_type = ABS_X; break;
			case 'y': adc->report_type = ABS_Y; break;
			default: adc->report_type = ABS_Z; break;
		};
	};

	/* simple boolean property is not overlay-friendly,
	 * so make it compatible with old approach but also overridable */
	snprintf(&buf[0], 16, "invert-abs%s", axis);
	if (device_property_present(dev, buf)) {
		if (device_property_read_u32(dev, buf, &invert)) {
			/* non-integer: present = invert */
			adc->invert = true;
		} else {
			/* int value: 0 = normal, 1 = invert */
			adc->invert = (invert != 0);
		}
	} else {
		/* no property: normal */
		adc->invert = false;
	}

	snprintf(&buf[0], 16, "abs_%s-p-tuning", axis);
	if (device_property_read_u32(dev, buf, &adc->tuning_p)) {
		adc->tuning_p = ADC_TUNING_DEFAULT;
	}

	snprintf(&buf[0], 16, "abs_%s-n-tuning", axis);
	if (device_property_read_u32(dev, buf, &adc->tuning_n)) {
		adc->tuning_n = ADC_TUNING_DEFAULT;
	}
}

/*----------------------------------------------------------------------------*/
static int rocknix_play_effect(struct input_dev *dev, void *data,
			       struct ff_effect *effect)
{
	struct joypad *joypad = data;
	u64 period;
	u64 duty;
	u32 level;

	if (!effect || !joypad->pwm)
		return 0;
	if (effect->type != FF_RUMBLE)
		return 0;

	level = effect->u.rumble.strong_magnitude ?
		(u32)effect->u.rumble.strong_magnitude + joypad->boost_strong :
		(u32)effect->u.rumble.weak_magnitude + joypad->boost_weak;
	if (level > 0xffff)
		level = 0xffff;
	period = joypad->pwm_state.period;
	duty = (u64)level * period / 65535;
	if (joypad->invert_rumble)
		duty = period - duty;
	joypad->pwm_state.duty_cycle = duty;
	pwm_apply_might_sleep(joypad->pwm, &joypad->pwm_state);
	return 0;
}

/*----------------------------------------------------------------------------*/
static int rocknix_rumble_setup(struct device *dev, struct input_dev *input,
				struct joypad *joypad)
{
	int err;

	joypad->pwm = devm_pwm_get(dev, "enable");
	if (IS_ERR(joypad->pwm)) {
		err = PTR_ERR(joypad->pwm);
		/* V20_NO_RUMBLE_PWM_SUPPORT: no pwms property yields -EINVAL */
		if (err == -ENODEV || err == -ENOENT || err == -EINVAL) {
			dev_warn(dev, "no rumble pwm\n");
			joypad->pwm = NULL;
			return 0;
		}
		return err;
	}

	pwm_init_state(joypad->pwm, &joypad->pwm_state);
	joypad->pwm_state.enabled = true;
	joypad->pwm_state.duty_cycle = 0;
	err = pwm_apply_might_sleep(joypad->pwm, &joypad->pwm_state);
	if (err)
		return err;

	input_set_capability(input, EV_FF, FF_RUMBLE);
	err = input_ff_create_memless(input, joypad, rocknix_play_effect);
	if (err && err != -ENOSYS)
		return err;
	return 0;
}

/*----------------------------------------------------------------------------*/
static int joypad_gpio_setup(struct device *dev, struct joypad *joypad)
{
	struct device_node *node, *pp;
	int nbtn;

	node = dev->of_node;
	if (!node)
		return -ENODEV;

	joypad->gpios = devm_kzalloc(dev, joypad->bt_gpio_count *
				sizeof(struct bt_gpio), GFP_KERNEL);

	if (!joypad->gpios) {
		dev_err(dev, "devm_kzmalloc error!");
		return -ENOMEM;
	}

	nbtn = 0;
	// TODO: once we no longer support versions < 6.11,
	// use for_each_child_of_node_scoped.
	for_each_child_of_node(node, pp) {
		struct bt_gpio *gpio = &joypad->gpios[nbtn++];

		gpio->label = of_get_property(pp, "label", NULL);

		gpio->desc = devm_fwnode_gpiod_get(dev, of_fwnode_handle(pp),
                        NULL, GPIOD_IN, gpio->label);
		if (IS_ERR(gpio->desc)) {
			int error = PTR_ERR(gpio->desc);
			dev_err(dev,
				"Failed to request GPIO %s, error %d\n",
				gpio->label, error);
			of_node_put(pp);
			return error;
		}
		if (of_property_read_u32(pp, "linux,code", &gpio->linux_code)) {
			dev_err(dev, "Button without keycode: %s\n",
				gpio->label);
			of_node_put(pp);
			return -EINVAL;
		}
		if (of_property_read_u32(pp, "linux,input-type",
				&gpio->report_type))
			gpio->report_type = EV_KEY;
		if (gpio->report_type == EV_ABS && gpio->linux_code > ABS_MAX) {
			dev_err(dev, "Invalid EV_ABS code %u for %s\n",
				gpio->linux_code, gpio->label);
			of_node_put(pp);
			return -EINVAL;
		}
		gpio->input_value = 0;
		{
			u32 input_value;

			if (!of_property_read_u32(pp, "linux,input-value",
						  &input_value))
				gpio->input_value = (s32)input_value;
		}
	}
	if (nbtn == 0)
		return -EINVAL;

	return	0;
}

/*----------------------------------------------------------------------------*/
static int joypad_input_setup(struct device *dev, struct joypad *joypad)
{
	struct input_dev *input;
	int nbtn, error;
	u32 joypad_bustype = BUS_USB;
	u32 joypad_vendor = 0;
	u32 joypad_revision = 0;
	u32 joypad_product = 0;

	input = devm_input_allocate_device(dev);
	if (!input) {
		dev_err(dev, "no memory for input device\n");
		return -ENOMEM;
	}

	input_set_drvdata(input, joypad);
	joypad->input = input;

	input->name = DRV_NAME;

	device_property_read_string(dev, "joypad-name", &input->name);
	input->phys = DRV_NAME"/input0";

	device_property_read_u32(dev, "joypad-bustype", &joypad_bustype);
	device_property_read_u32(dev, "joypad-vendor", &joypad_vendor);
	device_property_read_u32(dev, "joypad-revision", &joypad_revision);
	device_property_read_u32(dev, "joypad-product", &joypad_product);
	input->id.bustype = (u16)joypad_bustype;
	input->id.vendor  = (u16)joypad_vendor;
	input->id.product = (u16)joypad_product;
	input->id.version = (u16)joypad_revision;

	/* IIO ADC key setup (0 mv ~ 1800 mv) * adc->scale */
	__set_bit(EV_ABS, input->evbit);

	// Set mapped ones on dt
	for(nbtn = 0; nbtn < joypad->chan_count; nbtn++) {
		struct bt_adc *adc = &joypad->adcs[nbtn];
		input_set_abs_params(input, adc->report_type,
				adc->min, adc->max,
				joypad->bt_adc_fuzz,
				joypad->bt_adc_flat);
		dev_info(dev,
			"axis %s: SCALE = %d, ABS min = %d, max = %d,"
			" fuzz = %d, flat = %d, deadzone = %d\n",
			adc->axis, adc->scale, adc->min, adc->max,
			joypad->bt_adc_fuzz, joypad->bt_adc_flat,
			joypad->bt_adc_deadzone);
		dev_info(dev,
			"axis %s: adc tuning_p = %d, adc tuning_n = %d invert = %d\n",
			adc->axis, adc->tuning_p, adc->tuning_n, adc->invert);
	}

	/* GPIO key setup */
	__set_bit(EV_KEY, input->evbit);
	input_set_capability(input, EV_KEY, BTN_MODE);
	for(nbtn = 0; nbtn < joypad->bt_gpio_count; nbtn++) {
		struct bt_gpio *gpio = &joypad->gpios[nbtn];
		if (gpio->report_type == EV_ABS)
			input_set_abs_params(input, gpio->linux_code,
					     -1, 1, 0, 0);
		else
			input_set_capability(input, gpio->report_type,
					     gpio->linux_code);
	}

	error = rocknix_rumble_setup(dev, input, joypad);
	if (error) {
		dev_err(dev, "unable to register rumble, err=%d\n", error);
		return error;
	}

	if (joypad->auto_repeat)
		__set_bit(EV_REP, input->evbit);

	joypad->dev = dev;

	input->open  = joypad_open;
	input->close = joypad_close;

	error = input_setup_polling(input, joypad_poll);
	if (error) {
		dev_err(dev, "unable to set up polling, err=%d\n", error);
		return error;
	}
	input_set_poll_interval(input, joypad->poll_interval);

	error = input_register_device(input);
	if (error) {
		dev_err(dev, "unable to register input device, err=%d\n",
			error);
		return error;
	}

	return 0;
}

/*----------------------------------------------------------------------------*/
static int joypad_dt_parse(struct device *dev, struct joypad *joypad)
{
	int error = 0;

	/* initialize values from device-tree */
	device_property_read_u32(dev, "button-adc-fuzz",
				&joypad->bt_adc_fuzz);
	device_property_read_u32(dev, "button-adc-flat",
				&joypad->bt_adc_flat);
	device_property_read_u32(dev, "button-adc-scale",
				&joypad->bt_adc_scale);
	device_property_read_u32(dev, "button-adc-deadzone",
				&joypad->bt_adc_deadzone);

	joypad->chan_count = of_property_count_strings(dev->of_node,
		"io-channel-names");
	if (joypad->chan_count < 0)
		joypad->chan_count = 0; /* V20_GPIO_ONLY_SUPPORT: no ADC channels */

	device_property_read_u32(dev, "poll-interval",
				&joypad->poll_interval);

	joypad->auto_repeat = device_property_present(dev, "autorepeat");

	joypad->invert_rumble = device_property_present(dev, "invert-rumble");
	device_property_read_u32(dev, "rumble-boost-weak", &joypad->boost_weak);
	device_property_read_u32(dev, "rumble-boost-strong", &joypad->boost_strong);

	joypad->bt_gpio_count = device_get_child_node_count(dev);

	if ((joypad->chan_count == 0) && (joypad->bt_gpio_count == 0)) {
		dev_err(dev, "adc key = %d, gpio key = %d error!",
			joypad->chan_count, joypad->bt_gpio_count);
		return -EINVAL;
	}

	if (joypad->chan_count > 0) {
		error = joypad_adc_setup(dev, joypad);
		if (error)
			return error;

		error = joypad_iochannel_setup(dev, joypad);
		if (error)
			return error;
	}

	error = joypad_gpio_setup(dev, joypad);
	if (error)
		return error;

	dev_info(dev, "adc key cnt = %d, gpio key cnt = %d\n",
			joypad->chan_count, joypad->bt_gpio_count);

	return error;
}

/*----------------------------------------------------------------------------*/
static int joypad_probe(struct platform_device *pdev)
{
	struct joypad *joypad;
	struct device *dev = &pdev->dev;
	int error;

	joypad = devm_kzalloc(dev, sizeof(struct joypad), GFP_KERNEL);
	if (!joypad) {
		dev_err(dev, "joypad devm_kzmalloc error!");
		return -ENOMEM;
	}

	/* device tree data parse */
	error = joypad_dt_parse(dev, joypad);
	if (error) {
		dev_err(dev, "dt parse error!(err = %d)\n", error);
		return error;
	}

	mutex_init(&joypad->lock);
	platform_set_drvdata(pdev, joypad);

	/* poll input device setup */
	error = joypad_input_setup(dev, joypad);
	if (error) {
		dev_err(dev, "input setup failed!(err = %d)\n", error);
		return error;
	}

	joypad_mode_handler.private = joypad;
	error = input_register_handler(&joypad_mode_handler);
	if (error) {
		dev_warn(dev, "mode key handler not registered: %d\n", error);
	} else {
		joypad->mode_handler_registered = true;
	}

	dev_info(dev, "probe success\n");
	return 0;
}

/*----------------------------------------------------------------------------*/
static int joypad_remove(struct platform_device *pdev)
{
	struct joypad *joypad = platform_get_drvdata(pdev);

	if (joypad && joypad->mode_handler_registered) {
		input_unregister_handler(&joypad_mode_handler);
		joypad->mode_handler_registered = false;
	}
	return 0;
}

/*----------------------------------------------------------------------------*/
static const struct of_device_id joypad_of_match[] = {
	{ .compatible = "rocknix-joypad", },
	{},
};

MODULE_DEVICE_TABLE(of, joypad_of_match);

/*----------------------------------------------------------------------------*/
static struct platform_driver joypad_driver = {
	.probe = joypad_probe,
	.remove = joypad_remove,
	.driver = {
		.name = DRV_NAME,
		.of_match_table = of_match_ptr(joypad_of_match),
	},
};

/*----------------------------------------------------------------------------*/
static int __init joypad_init(void)
{
	return platform_driver_register(&joypad_driver);
}

/*----------------------------------------------------------------------------*/
static void __exit joypad_exit(void)
{
	platform_driver_unregister(&joypad_driver);
}

/*----------------------------------------------------------------------------*/
late_initcall(joypad_init);
module_exit(joypad_exit);

/*----------------------------------------------------------------------------*/
MODULE_AUTHOR("ROCKNIX");
MODULE_DESCRIPTION("ROCKNIX joypad driver");
MODULE_LICENSE("GPL");
MODULE_ALIAS("platform:" DRV_NAME);
MODULE_INFO(intree, "Y");
MODULE_IMPORT_NS(IIO_CONSUMER);

/*----------------------------------------------------------------------------*/
