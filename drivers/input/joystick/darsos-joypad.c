// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * dArsOS handheld joypad, derived from the ROCKNIX joypad driver
 *
 * Copyright (C) 2024 ROCKNIX (https://github.com/ROCKNIX)
 */


#include <linux/delay.h>
#include <linux/gpio/consumer.h>
#include <linux/iio/consumer.h>
#include <linux/input.h>
#include <linux/math.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/of_platform.h>
#include <linux/serdev.h>
#include <linux/platform_device.h>
#include <linux/pwm.h>
#include <linux/workqueue.h>

#define DRV_NAME "darsos-joypad"

/* Keep SDL button indices stable even on boards without stick switches. */
static const u16 buttons[] = {
	BTN_SOUTH, BTN_EAST, BTN_NORTH, BTN_WEST, BTN_TL, BTN_TR,
	BTN_TL2, BTN_TR2, BTN_SELECT, BTN_START, BTN_MODE, BTN_THUMBL,
	BTN_THUMBR, BTN_DPAD_UP, BTN_DPAD_DOWN, BTN_DPAD_LEFT, BTN_DPAD_RIGHT,
	BTN_TRIGGER_HAPPY1,
};
static const u16 axes[] = { ABS_X, ABS_Y, ABS_RX, ABS_RY };
static const char * const axis_names[] = { "x", "y", "rx", "ry" };

struct pad_axis {
	struct iio_channel *adc;
	unsigned int selector;
	int center;
	bool invert;
};

struct pad_key {
	u32 code;
	struct gpio_desc *gpio;
	struct pwm_device *pwm;
	struct iio_channel *adc;
	u32 low, high;
	const char *channel;
	int sample;
	struct pad_key *source;
};

struct joypad {
	struct device *dev;
	struct input_dev *input;
	struct input_handler mode;
	struct mutex frame_lock;
	struct pad_axis axis[4];
	struct gpio_descs *mux;
	u32 settle_us, half_mv, deadzone;
	struct gpio_desc *motor;
	struct pwm_device *pwm;
	struct pwm_state state;
	bool inverted;
	struct work_struct rumble;
	unsigned int level;
	unsigned int nkeys;
	struct pad_key keys[];
};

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
	handle->name = "darsos-joypad-mode";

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

static const struct input_handler joypad_mode_handler = {
	.filter = joypad_mode_filter,
	.connect = joypad_mode_connect,
	.disconnect = joypad_mode_disconnect,
	.name = "darsos-joypad-mode",
	.id_table = joypad_mode_ids,
};

static int read_axis(struct joypad *pad, struct pad_axis *axis, int *mv)
{
	int i;

	if (pad->mux) {
		for (i = 0; i < pad->mux->ndescs; i++)
			gpiod_set_value_cansleep(pad->mux->desc[i],
						 !!(axis->selector & BIT(i)));
		usleep_range(pad->settle_us, pad->settle_us + 50);
	}
	return iio_read_channel_processed(axis->adc, mv);
}

static int pad_open(struct input_dev *input)
{
	struct joypad *pad = input_get_drvdata(input);
	int i, mv;

	for (i = 0; i < ARRAY_SIZE(axes); i++) {
		struct pad_axis *axis = &pad->axis[i];

		if (!axis->adc)
			continue;
		axis->center = pad->half_mv;
		if (!read_axis(pad, axis, &mv) && mv > pad->half_mv / 2 &&
		    mv < pad->half_mv * 3 / 2)
			axis->center = mv;
	}
	return 0;
}

static void poll_stick(struct joypad *pad, int first)
{
	int i, mv, v[2], mag, dz = pad->deadzone;

	if (!pad->axis[first].adc)
		return;
	for (i = 0; i < 2; i++) {
		struct pad_axis *axis = &pad->axis[first + i];

		if (read_axis(pad, axis, &mv) < 0)
			return;
		mv = clamp(mv - axis->center, -(int)pad->half_mv, (int)pad->half_mv);
		v[i] = axis->invert ? -mv : mv;
	}

	mag = int_sqrt(v[0] * v[0] + v[1] * v[1]);
	for (i = 0; i < 2; i++) {
		int value = 0;

		if (mag > dz)
			value = div_s64((s64)v[i] * (mag - dz) * 32767,
					mag * (pad->half_mv - dz));
		input_report_abs(pad->input, axes[first + i],
				 clamp(value, -32768, 32767));
	}
}

static int sample_key(struct pad_key *key)
{
	struct pwm_capture capture = {};
	int ret, value;

	if (key->gpio)
		return gpiod_get_value_cansleep(key->gpio);
	if (key->pwm) {
		ret = pwm_capture(key->pwm, &capture, 10);
		if (ret < 0 || !capture.period || capture.duty_cycle > capture.period)
			return -ENODATA;
		value = div_u64((u64)capture.duty_cycle * 1000, capture.period);
	} else {
		ret = iio_read_channel_processed(key->adc, &value);
		if (ret < 0 || value < 0)
			return -EIO;
	}
	return value;
}

static void pad_poll(struct input_dev *input)
{
	struct joypad *pad = input_get_drvdata(input);
	int i, value;

	for (i = 0; i < pad->nkeys; i++) {
		struct pad_key *key = &pad->keys[i];

		/* Sample each resistor ladder or PWM input once per scan. */
		if (!key->source)
			key->sample = sample_key(key);
		value = key->source ? key->source->sample : key->sample;
		if (value >= 0 || key->pwm)
			input_report_key(input, key->code, value >= 0 &&
					 value >= key->low && value < key->high);
	}
	poll_stick(pad, 0);
	poll_stick(pad, 2);
	input_sync(input);
}

static int set_motor(struct joypad *pad, unsigned int level)
{
	u64 duty;

	if (pad->motor) {
		gpiod_set_value_cansleep(pad->motor, !!level);
		return 0;
	}
	duty = mul_u64_u32_div(pad->state.period, level, U16_MAX);
	pad->state.duty_cycle = pad->inverted ? pad->state.period - duty : duty;
	return pwm_apply_might_sleep(pad->pwm, &pad->state);
}

static void motor_work(struct work_struct *work)
{
	struct joypad *pad = container_of(work, struct joypad, rumble);

	if (set_motor(pad, READ_ONCE(pad->level)))
		dev_warn_ratelimited(pad->dev, "cannot update rumble PWM\n");
}

/* The memless callback runs with the input event spinlock held. */
static int play_effect(struct input_dev *input, void *data, struct ff_effect *effect)
{
	struct joypad *pad = data;

	WRITE_ONCE(pad->level, max(effect->u.rumble.strong_magnitude,
				   effect->u.rumble.weak_magnitude));
	schedule_work(&pad->rumble);
	return 0;
}

static void stop_motor(void *data)
{
	struct joypad *pad = data;

	cancel_work_sync(&pad->rumble);
	set_motor(pad, 0);
}

static int setup_motor(struct joypad *pad)
{
	struct device *dev = pad->dev;
	int ret;

	pad->motor = devm_gpiod_get_optional(dev, "rumble", GPIOD_OUT_LOW);
	if (IS_ERR(pad->motor))
		return PTR_ERR(pad->motor);
	if (device_property_match_string(dev, "pwm-names", "rumble") >= 0) {
		if (pad->motor)
			return -EINVAL;
		pad->pwm = devm_pwm_get(dev, "rumble");
		if (IS_ERR(pad->pwm))
			return PTR_ERR(pad->pwm);
		pad->inverted = device_property_read_bool(dev, "invert-rumble");
		pwm_init_state(pad->pwm, &pad->state);
		pad->state.enabled = true;
	} else if (!pad->motor) {
		return 0;
	}

	INIT_WORK(&pad->rumble, motor_work);
	ret = set_motor(pad, 0);
	if (ret)
		return ret;
	return devm_add_action_or_reset(dev, stop_motor, pad);
}

static int setup_sticks(struct joypad *pad)
{
	struct device *dev = pad->dev;
	struct device_node *np = dev->of_node;
	struct iio_channel *shared = NULL;
	struct gpio_desc *enable;
	const char *name;
	char prop[20];
	int i, n, idx;

	pad->half_mv = 900;
	pad->settle_us = 100;
	of_property_read_u32(np, "axis-half-range-mv", &pad->half_mv);
	of_property_read_u32(np, "button-adc-deadzone", &pad->deadzone);
	of_property_read_u32(np, "mux-settle-us", &pad->settle_us);
	if (pad->half_mv > 10000 || pad->deadzone >= pad->half_mv ||
	    !pad->settle_us || pad->settle_us > 10000)
		return -EINVAL;

	pad->mux = devm_gpiod_get_array_optional(dev, "mux", GPIOD_OUT_LOW);
	if (IS_ERR(pad->mux))
		return PTR_ERR(pad->mux);
	if (pad->mux) {
		n = of_property_count_strings(np, "mux-axes");
		if ((n != 2 && n != 4) || pad->mux->ndescs != (n == 4 ? 2 : 1))
			return -EINVAL;
		enable = devm_gpiod_get_optional(dev, "mux-enable", GPIOD_OUT_HIGH);
		if (IS_ERR(enable))
			return PTR_ERR(enable);
		shared = devm_iio_channel_get(dev, "mux");
		if (IS_ERR(shared))
			return PTR_ERR(shared);
	} else {
		if (of_property_present(np, "mux-axes"))
			return -EINVAL;
		n = ARRAY_SIZE(axes);
	}
	for (i = 0; i < n; i++) {
		struct pad_axis *axis;

		if (shared) {
			if (of_property_read_string_index(np, "mux-axes", i, &name))
				return -EINVAL;
			idx = match_string(axis_names, ARRAY_SIZE(axis_names), name);
			if (idx < 0 || pad->axis[idx].adc)
				return -EINVAL;
		} else {
			idx = i;
			name = axis_names[i];
			if (of_property_match_string(np, "io-channel-names", name) < 0)
				continue;
		}
		axis = &pad->axis[idx];
		axis->adc = shared ?: devm_iio_channel_get(dev, name);
		if (IS_ERR(axis->adc))
			return PTR_ERR(axis->adc);
		axis->selector = i;
		snprintf(prop, sizeof(prop), "invert-abs%s", name);
		axis->invert = of_property_read_bool(np, prop);
	}
	for (i = 0; i < ARRAY_SIZE(axes); i += 2)
		if (!!pad->axis[i].adc != !!pad->axis[i + 1].adc)
			return -EINVAL;
	return 0;
}

static int setup_key(struct joypad *pad, struct device_node *np)
{
	struct device *dev = pad->dev;
	struct pad_key *key = &pad->keys[pad->nkeys];
	bool gpio = of_property_present(np, "gpios");
	bool adc = of_property_present(np, "adc-channel");
	bool pwm = of_property_present(np, "pwm-channel");
	const char *name;
	u32 range[2];
	int i;

	if (gpio + adc + pwm != 1 || of_property_read_u32(np, "linux,code", &key->code))
		return -EINVAL;
	for (i = 0; i < ARRAY_SIZE(buttons); i++)
		if (buttons[i] == key->code)
			break;
	if (i == ARRAY_SIZE(buttons))
		return -EINVAL;
	for (i = 0; i < pad->nkeys; i++)
		if (key->code == pad->keys[i].code)
			return -EINVAL;
	if (gpio) {
		key->low = 1;
		key->high = 2;
		key->gpio = devm_fwnode_gpiod_get_index(dev, of_fwnode_handle(np),
							NULL, 0, GPIOD_IN, np->name);
		if (IS_ERR(key->gpio))
			return PTR_ERR(key->gpio);
	} else {
		if (of_property_read_string(np, adc ? "adc-channel" : "pwm-channel", &name) ||
		    of_property_read_u32_array(np, adc ? "range-mv" : "duty-permille",
					       range, 2) || range[0] >= range[1])
			return -EINVAL;
		key->low = range[0];
		key->high = range[1];
		key->channel = name;
		for (i = 0; i < pad->nkeys; i++) {
			struct pad_key *prev = &pad->keys[i];

			if (!prev->channel || !!prev->adc != adc ||
			    strcmp(prev->channel, name))
				continue;
			if (key->low < prev->high && prev->low < key->high)
				return -EINVAL;
			key->source = prev->source ?: prev;
			key->adc = prev->adc;
			key->pwm = prev->pwm;
		}
		if (pwm && (range[1] > 1001 || !strcmp(name, "rumble")))
			return -EINVAL;
		if (key->source) {
			pad->nkeys++;
			return 0;
		}
		if (adc) {
			key->adc = devm_iio_channel_get(dev, name);
			if (IS_ERR(key->adc))
				return PTR_ERR(key->adc);
		} else {
			key->pwm = devm_pwm_get(dev, name);
			if (IS_ERR(key->pwm))
				return PTR_ERR(key->pwm);
			if (!key->pwm->chip->ops->capture)
				return -EOPNOTSUPP;
		}
	}
	pad->nkeys++;
	return 0;
}

static void unregister_mode(void *data)
{
	input_unregister_handler(data);
}

static int pad_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct device_node *child;
	struct input_dev *input;
	struct joypad *pad;
	bool forward = device_property_read_bool(dev, "forward-home");
	unsigned int count = of_get_available_child_count(dev->of_node);
	u32 interval = 10;
	int ret, i;

	if (count > ARRAY_SIZE(buttons))
		return -EINVAL;
	pad = devm_kzalloc(dev, struct_size(pad, keys, count), GFP_KERNEL);
	if (!pad)
		return -ENOMEM;
	pad->dev = dev;
	mutex_init(&pad->frame_lock);
	platform_set_drvdata(pdev, pad);
	device_property_read_u32(dev, "poll-interval", &interval);
	if (!interval || interval > 1000)
		return -EINVAL;
	ret = setup_sticks(pad);
	if (ret)
		return dev_err_probe(dev, ret, "invalid stick configuration\n");
	for_each_available_child_of_node(dev->of_node, child) {
		ret = setup_key(pad, child);
		if (!ret && forward && pad->keys[pad->nkeys - 1].code == BTN_MODE)
			ret = -EINVAL;
		if (ret) {
			dev_err_probe(dev, ret, "cannot configure %pOF\n", child);
			of_node_put(child);
			return ret;
		}
	}
	ret = setup_motor(pad);
	if (ret)
		return dev_err_probe(dev, ret, "cannot configure motor\n");

	input = devm_input_allocate_device(dev);
	if (!input)
		return -ENOMEM;
	pad->input = input;
	input_set_drvdata(input, pad);
	input->name = "darsos_gamepad";
	input->phys = DRV_NAME "/input0";
	input->id.bustype = BUS_HOST;
	input->id.vendor = 0x0133;
	input->id.product = 0x1188;
	input->open = pad_open;
	for (i = 0; i < ARRAY_SIZE(buttons); i++)
		input_set_capability(input, EV_KEY, buttons[i]);
	for (i = 0; i < ARRAY_SIZE(axes); i++)
		input_set_abs_params(input, axes[i], -32768, 32767, 128, 2500);
	if (pad->motor || pad->pwm) {
		input_set_capability(input, EV_FF, FF_RUMBLE);
		ret = input_ff_create_memless(input, pad, play_effect);
		if (ret)
			return ret;
	}
	if (pad->nkeys || pad->axis[0].adc || pad->axis[2].adc) {
		ret = input_setup_polling(input, pad_poll);
		if (ret)
			return ret;
		input_set_poll_interval(input, interval);
	}
	ret = input_register_device(input);
	if (ret || !forward)
		return ret;
	pad->mode = joypad_mode_handler;
	pad->mode.private = pad;
	ret = input_register_handler(&pad->mode);
	if (ret)
		return ret;
	return devm_add_action_or_reset(dev, unregister_mode, &pad->mode);
}

static int pad_suspend(struct device *dev)
{
	struct joypad *pad = dev_get_drvdata(dev);

	if (pad->motor || pad->pwm)
		stop_motor(pad);
	return 0;
}

static DEFINE_SIMPLE_DEV_PM_OPS(pad_pm, pad_suspend, NULL);

static const struct of_device_id pad_match[] = {
	{ .compatible = DRV_NAME },
	{}
};
MODULE_DEVICE_TABLE(of, pad_match);

static struct platform_driver pad_driver = {
	.probe = pad_probe,
	.driver = {
		.name = DRV_NAME,
		.of_match_table = pad_match,
		.pm = pm_sleep_ptr(&pad_pm),
	},
};

#if IS_REACHABLE(CONFIG_SERIAL_DEV_BUS)
/* One RX-only UART per half. Both send complete button and stick snapshots. */
struct pad_port {
	struct joypad *pad;
	bool tsps, right;
	u8 frame[20];
	unsigned int used;
};

static const s8 key_bits[2][2][ARRAY_SIZE(buttons)] = {
	{
		{ -1, -1, -1, -1, 0, -1, 1, -1, -1, -1, 7, -1, -1, 2, 5, 3, 4, -1 },
		{ 4, 5, 2, 3, -1, 0, -1, 1, 6, 7, -1, -1, -1, -1, -1, -1, -1, -1 },
	}, {
		{ -1, -1, -1, -1, 10, -1, 12, -1, -1, -1, 16, 14, -1, 4, 5, 6, 7, -1 },
		{ 0, 8, 1, 9, -1, 11, -1, 13, 2, 3, -1, -1, 15, -1, -1, -1, -1, -1 },
	},
};

static void report_frame(struct pad_port *port)
{
	const s8 *map = key_bits[port->tsps][port->right];
	struct input_dev *input = port->pad->input;
	const u8 *p = port->frame;
	unsigned int mask = p[2];
	int i, off, raw;

	if (port->tsps)
		mask |= p[3] << 8 | p[4] << 16;
	mutex_lock(&port->pad->frame_lock);
	for (i = 0; i < ARRAY_SIZE(buttons); i++)
		if (map[i] >= 0)
			input_report_key(input, buttons[i], !!(mask & BIT(map[i])));
	for (i = 0; i < 2; i++) {
		off = (port->tsps ? 6 + 4 * port->right : 3) + 2 * i;
		raw = port->tsps ? p[off] + 256 * p[off + 1] :
				   256 * p[off] + p[off + 1];
		if (raw <= 4095)
			input_report_abs(input, axes[2 * port->right + i],
					 (raw - 2048) * 16);
	}
	input_sync(input);
	mutex_unlock(&port->pad->frame_lock);
}

static int pad_receive(struct serdev_device *serdev, const u8 *data, size_t count)
{
	struct pad_port *port = serdev_device_get_drvdata(serdev);
	unsigned int len = port->tsps ? 20 : 8;
	size_t i;
	u8 *next;

	for (i = 0; i < count; i++) {
		if (!port->used && data[i] != 0xff)
			continue;
		port->frame[port->used++] = data[i];
		if (port->used < len)
			continue;
		if (data[i] == 0xfe) {
			report_frame(port);
			port->used = 0;
			continue;
		}
		next = memchr(port->frame + 1, 0xff, len - 1);
		port->used = next ? len - (next - port->frame) : 0;
		if (next)
			memmove(port->frame, next, port->used);
	}
	return count;
}

static const struct serdev_device_ops port_ops = {
	.receive_buf = pad_receive,
};

static int port_probe(struct serdev_device *serdev)
{
	struct device *dev = &serdev->dev;
	struct platform_device *parent;
	struct device_node *np;
	struct pad_port *port;
	int ret;

	port = devm_kzalloc(dev, sizeof(*port), GFP_KERNEL);
	if (!port)
		return -ENOMEM;
	np = of_parse_phandle(dev->of_node, "joypad", 0);
	if (!np)
		return -EINVAL;
	parent = of_find_device_by_node(np);
	of_node_put(np);
	if (!parent)
		return -EPROBE_DEFER;
	/* Close both UARTs before the shared input device can disappear. */
	device_lock(&parent->dev);
	if (!platform_get_drvdata(parent)) {
		ret = -EPROBE_DEFER;
	} else if (parent->dev.driver != &pad_driver.driver) {
		ret = -EINVAL;
	} else if (!device_link_add(dev, &parent->dev, DL_FLAG_AUTOREMOVE_CONSUMER)) {
		ret = -EINVAL;
	} else {
		port->pad = platform_get_drvdata(parent);
		ret = 0;
	}
	device_unlock(&parent->dev);
	put_device(&parent->dev);
	if (ret)
		return ret;

	port->right = device_property_read_bool(dev, "right-half");
	port->tsps = of_device_is_compatible(dev->of_node, "trimui,tsps-pad");
	serdev_device_set_drvdata(serdev, port);
	serdev_device_set_client_ops(serdev, &port_ops);
	ret = devm_serdev_device_open(dev, serdev);
	if (ret)
		return ret;
	serdev_device_set_flow_control(serdev, false);
	return serdev_device_set_baudrate(serdev, 19200) ? 0 : -EIO;
}

static const struct of_device_id port_match[] = {
	{ .compatible = "trimui,tsp-pad" },
	{ .compatible = "trimui,tsps-pad" },
	{}
};
MODULE_DEVICE_TABLE(of, port_match);

static struct serdev_device_driver port_driver = {
	.probe = port_probe,
	.driver = {
		.name = DRV_NAME "-uart",
		.of_match_table = port_match,
	},
};

static int __init pad_init(void)
{
	int ret = platform_driver_register(&pad_driver);

	if (ret)
		return ret;
	ret = serdev_device_driver_register(&port_driver);
	if (ret)
		platform_driver_unregister(&pad_driver);
	return ret;
}
module_init(pad_init);

static void __exit pad_exit(void)
{
	serdev_device_driver_unregister(&port_driver);
	platform_driver_unregister(&pad_driver);
}
module_exit(pad_exit);
#else
module_platform_driver(pad_driver);
#endif

MODULE_DESCRIPTION("dArsOS handheld joypad");
MODULE_LICENSE("GPL");
