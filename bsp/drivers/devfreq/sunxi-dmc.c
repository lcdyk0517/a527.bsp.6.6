/* SPDX-License-Identifier: GPL-2.0-or-later */
/* Copyright(c) 2020 - 2023 Allwinner Technology Co.,Ltd. All rights reserved. */
/*
 * Allwinner GPU power domain support.
 *
 * Copyright (C) 2019 Allwinner Technology, Inc.
 *	fanqinghua <fanqinghua@allwinnertech.com>
 *
 * Implementation of gpu specific power domain control which is used in
 * conjunction with runtime-pm. Support for both device-tree and non-device-tree
 * based power domain support is included.
 *
 * This program is free software; you can redistribute it and/or modify
 * it under the terms of the GNU General Public License version 2 as
 * published by the Free Software Foundation.
 */
#include <sunxi-log.h>
#include <linux/clk.h>
#include <linux/delay.h>
#include <linux/devfreq.h>
#include <linux/devfreq-event.h>
#include <linux/input.h>
#include <linux/jiffies.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/of.h>
#include <linux/of_address.h>
#include <linux/of_device.h>
#include <linux/platform_device.h>
#include <linux/pm_opp.h>
#include <linux/suspend.h>
#include <linux/time.h>
#include "../crashdump/sunxi-crashdump.h"

#define DRIVER_NAME	"devfreq Driver"
#define DEVFREQ_EN 0x4

static bool v20_manual;
module_param(v20_manual, bool, 0444);

struct sunxi_dmcfreq {
	struct device *dev;
	struct devfreq *devfreq;
	struct devfreq_dev_profile profile;
	struct devfreq_simple_ondemand_data ondemand_data;
	struct clk *dmc_clk;
	struct devfreq_event_dev *edev;
	struct mutex lock;

	int input_boost_enable;
	int input_boost_time;
	struct input_handler input_handler;
	atomic_t input_set_target_max;
	struct workqueue_struct *boost_workqueue;
	struct work_struct boost_work;
	struct timer_list boost_timer;

	unsigned long rate, target_rate;
};

static const struct input_device_id sunxi_dmcfreq_input_ids[] = {
	{
		.flags = INPUT_DEVICE_ID_MATCH_EVBIT |
			INPUT_DEVICE_ID_MATCH_ABSBIT,
		.evbit = { BIT_MASK(EV_ABS) },
		.absbit = { [BIT_WORD(ABS_MT_POSITION_X)] =
			BIT_MASK(ABS_MT_POSITION_X) |
				BIT_MASK(ABS_MT_POSITION_Y) },
	},
	{
		.flags = INPUT_DEVICE_ID_MATCH_KEYBIT |
			INPUT_DEVICE_ID_MATCH_ABSBIT,
		.keybit = { [BIT_WORD(BTN_TOUCH)] = BIT_MASK(BTN_TOUCH) },
		.absbit = { [BIT_WORD(ABS_X)] =
			BIT_MASK(ABS_X) | BIT_MASK(ABS_Y) },
	},
	{
		.flags = INPUT_DEVICE_ID_MATCH_EVBIT,
		.evbit = { BIT_MASK(EV_KEY) },
	},
	{ },
};

static void sunxi_dmcfreq_timer_func(struct timer_list *timer)
{
	struct sunxi_dmcfreq *dmcfreq = container_of(timer, struct sunxi_dmcfreq, boost_timer);

	atomic_set(&dmcfreq->input_set_target_max, 0);
}

static void sunxi_boost_work_events(struct work_struct *work)
{
	struct sunxi_dmcfreq *dmcfreq = container_of(work, struct sunxi_dmcfreq, boost_work);

	if (!atomic_read(&dmcfreq->input_set_target_max)) {
		atomic_set(&dmcfreq->input_set_target_max, 1);
	} else {
		goto change_time;
	}

	mutex_lock(&(dmcfreq->devfreq)->lock);
	update_devfreq(dmcfreq->devfreq);
	mutex_unlock(&(dmcfreq->devfreq)->lock);

change_time:
	mod_timer(&dmcfreq->boost_timer, jiffies + msecs_to_jiffies(dmcfreq->input_boost_time));
}

static void sunxi_dmcfreq_input_event(struct input_handle *handle,
		unsigned int type,
		unsigned int code,
		int value)
{
	struct sunxi_dmcfreq *dmcfreq = handle->private;

	if (type != EV_ABS && type != EV_KEY)
		return;

	queue_work(dmcfreq->boost_workqueue, &dmcfreq->boost_work);
}

static int sunxi_dmcfreq_input_connect(struct input_handler *handler,
		struct input_dev *dev,
		const struct input_device_id *id)
{
	int error;
	struct input_handle *handle;
	struct sunxi_dmcfreq *dmcfreq = container_of(handler, struct sunxi_dmcfreq, input_handler);

	handle = kzalloc(sizeof(*handle), GFP_KERNEL);
	if (!handle)
		return -ENOMEM;

	handle->dev = dev;
	handle->handler = handler;
	handle->name = "dmcfreq";
	handle->private = dmcfreq;

	error = input_register_handle(handle);
	if (error)
		goto err2;

	error = input_open_device(handle);
	if (error)
		goto err1;

	return 0;
err1:
	input_unregister_handle(handle);
err2:
	kfree(handle);
	return error;
}

static void sunxi_dmcfreq_input_disconnect(struct input_handle *handle)
{
	input_close_device(handle);
	input_unregister_handle(handle);
	kfree(handle);
}

static void sunxi_dmcfreq_boost_init(struct sunxi_dmcfreq *dmcfreq)
{
	dmcfreq->boost_workqueue = create_singlethread_workqueue("dmcfreq_boost_workqueue");
	if (!dmcfreq->boost_workqueue) {
		sunxi_err(dmcfreq->dev, "Could not create boost workqueue\n");
		return;
	}
	flush_workqueue(dmcfreq->boost_workqueue);
	INIT_WORK(&dmcfreq->boost_work, sunxi_boost_work_events);

	timer_setup(&dmcfreq->boost_timer, sunxi_dmcfreq_timer_func, 0);

	dmcfreq->input_handler.event = sunxi_dmcfreq_input_event;
	dmcfreq->input_handler.connect = sunxi_dmcfreq_input_connect;
	dmcfreq->input_handler.disconnect = sunxi_dmcfreq_input_disconnect;
	dmcfreq->input_handler.name = "dmcfreq";
	dmcfreq->input_handler.id_table = sunxi_dmcfreq_input_ids;
	if (input_register_handler(&dmcfreq->input_handler)) {
		sunxi_err(dmcfreq->dev, "failed to register input handler\n");
		destroy_workqueue(dmcfreq->boost_workqueue);
		dmcfreq->boost_workqueue = NULL;
	}
}

static int sunxi_dmc_target(struct device *dev,
						unsigned long *freq, u32 flags)
{
	struct sunxi_dmcfreq *dmcfreq = dev_get_drvdata(dev);
	unsigned long target_rate;
	unsigned long last_rate_tmp;
	struct dev_pm_opp *opp;
	int rc = 0;
	unsigned int timeout;
	u64 start_time;
	u64 end_time;


	opp = devfreq_recommended_opp(dev, freq, flags);
	if (IS_ERR(opp))
		return PTR_ERR(opp);

	target_rate = dev_pm_opp_get_freq(opp);
	dev_pm_opp_put(opp);
	*freq = target_rate;
	dmcfreq->rate = clk_get_rate(dmcfreq->dmc_clk);

	if (dmcfreq->rate == target_rate)
		return 0;

	start_time = ktime_get();
	last_rate_tmp = dmcfreq->rate;
	/* start frequency scaling */
	mutex_lock(&dmcfreq->lock);
	rc = clk_set_rate(dmcfreq->dmc_clk, target_rate);
	if (rc)
		goto out;

	timeout = 200;
	while ((dmcfreq->rate = clk_get_rate(dmcfreq->dmc_clk)) != target_rate) {
		if (!timeout) {
			sunxi_err(dev, "change dram clock error!\n");
			rc = -ETIMEDOUT;
			goto out;
		}

		timeout--;
		cpu_relax();
		msleep(2);
	}

	devfreq_event_disable_edev(dmcfreq->edev);
	devfreq_event_enable_edev(dmcfreq->edev);

out:
	mutex_unlock(&dmcfreq->lock);
	end_time = ktime_get();
	sunxi_get_freq_info(dev, NULL, start_time, end_time, last_rate_tmp, target_rate);
	return rc;
}

static int sunxi_get_dev_status(struct device *dev,
				struct devfreq_dev_status *stat)
{
	struct sunxi_dmcfreq *dmcfreq = dev_get_drvdata(dev);
	int ret = 0;

	struct devfreq_event_data edata;
	ret = devfreq_event_get_event(dmcfreq->edev, &edata);
	if (ret < 0)
		return ret;

	stat->current_frequency = clk_get_rate(dmcfreq->dmc_clk);
	/* Let the governor apply its normal limits, even during input boost. */
	stat->busy_time = atomic_read(&dmcfreq->input_set_target_max) ?
			  edata.total_count : edata.load_count;
	stat->total_time = edata.total_count;

	return ret;
}

static int sunxi_dmcfreq_get_cur_freq(struct device *dev, unsigned long *freq)
{
	struct sunxi_dmcfreq *dmcfreq = dev_get_drvdata(dev);

	*freq = clk_get_rate(dmcfreq->dmc_clk);

	return 0;
}

static void sunxi_dmc_remove_opps(void *data)
{
	dev_pm_opp_remove_all_dynamic(data);
}

/*
 * The A133 DDR clock rounds up to the next firmware divider. Enumerate
 * that exact set without changing the clock. Reject incomplete tables and
 * rates above the boot frequency before devfreq can request a transition.
 */
static int sunxi_dmc_add_opps(struct sunxi_dmcfreq *dmc, u32 dram_div)
{
	unsigned int count = (dram_div & 0x1f) == 3 ? 4 : 8;
	unsigned long prev = 0;
	unsigned int i;
	int ret;

	ret = devm_add_action_or_reset(dmc->dev, sunxi_dmc_remove_opps, dmc->dev);
	if (ret)
		return ret;

	for (i = 0; i < count; i++) {
		long rate = clk_round_rate(dmc->dmc_clk, prev + 1);

		if (rate < 0)
			return rate;
		if (!i && dram_div == 0x07050403 && rate == 316800000 &&
		    (of_machine_is_compatible("powkiddy,v20") ||
		     of_machine_is_compatible("powkiddy,v90s")) &&
		    clk_round_rate(dmc->dmc_clk, ULONG_MAX) == 792000000)
			count = 8;
		if (rate <= prev || rate > dmc->rate)
			return -EINVAL;
		ret = dev_pm_opp_add(dmc->dev, rate, 0);
		if (ret)
			return ret;
		prev = rate;
	}

	return prev == dmc->rate ? 0 : -EINVAL;
}

static void sunxi_dmc_disable_event(void *data)
{
	devfreq_event_disable_edev(data);
}

static const struct of_device_id sunxi_dmcfreq_match[] = {
	{ .compatible = "allwinner,sunxi-dmc" },
	{},
};
MODULE_DEVICE_TABLE(of, sunxi_dmcfreq_match);

static int sunxi_dmcfreq_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct device_node *np = pdev->dev.of_node;
	struct device_node *dram_np;
	struct sunxi_dmcfreq *dmcfreq;
	const char *governor = DEVFREQ_GOV_PERFORMANCE;
	unsigned int tpr13;
	unsigned int dram_div;
	int rc = 0;

	dram_np = of_find_node_by_path("/dram");
	if (!dram_np) {
		sunxi_err(&pdev->dev, "failed to find dram node\n");
		return -ENODEV;
	}

	rc = of_property_read_u32(dram_np, "dram_para[30]", &tpr13);
	if (rc)
		rc = of_property_read_u32(dram_np, "dram_para30", &tpr13);
	if (of_property_read_u32(dram_np, "dram_para[24]", &dram_div) &&
	    of_property_read_u32(dram_np, "dram_para24", &dram_div))
		dram_div = 0;
	of_node_put(dram_np);
	if (rc)
		return dev_err_probe(dev, rc, "missing DRAM tpr13\n");

	dmcfreq = devm_kzalloc(dev, sizeof(*dmcfreq), GFP_KERNEL);
	if (!dmcfreq)
		return -ENOMEM;

	mutex_init(&dmcfreq->lock);

	dmcfreq->dev = dev;
	dmcfreq->dmc_clk = devm_clk_get(dev, "dram");
	if (IS_ERR(dmcfreq->dmc_clk))
		return dev_err_probe(dev, PTR_ERR(dmcfreq->dmc_clk), "missing DRAM clock\n");

	dmcfreq->rate = clk_get_rate(dmcfreq->dmc_clk);
	if (!(tpr13 & DEVFREQ_EN) || !dram_div) {
		sunxi_info(dev, "DRAM fixed at %lu Hz (firmware DFS %s, dividers %#x)\n",
			   dmcfreq->rate, tpr13 & DEVFREQ_EN ? "on" : "off", dram_div);
		return -ENODEV;
	}

	/* Both profiles require the same four Boot0 training slots.
	 * The clock provider handles any extra firmware requests.
	 */
	if (of_machine_is_compatible("powkiddy,v20") ||
	    of_machine_is_compatible("powkiddy,v90s")) {
		if (dram_div != 0x07050403)
			return dev_err_probe(dev, -EINVAL, "unexpected DDR3 dividers %#x\n",
					     dram_div);
		governor = v20_manual ?
			DEVFREQ_GOV_USERSPACE : DEVFREQ_GOV_SIMPLE_ONDEMAND;
	}

	dmcfreq->edev = devfreq_event_get_edev_by_phandle(dev, "devfreq-events", 0);
	if (IS_ERR(dmcfreq->edev))
		return dev_err_probe(dev, -EPROBE_DEFER, "waiting for DFI counter\n");

	rc = sunxi_dmc_add_opps(dmcfreq, dram_div);
	if (rc)
		return dev_err_probe(dev, rc, "invalid DRAM divider table %#x\n", dram_div);

	of_property_read_u32(np, "upthreshold",
			     &dmcfreq->ondemand_data.upthreshold);
	of_property_read_u32(np, "downdifferential",
			     &dmcfreq->ondemand_data.downdifferential);

	rc = devfreq_event_enable_edev(dmcfreq->edev);
	if (rc)
		return dev_err_probe(dev, rc, "cannot enable DFI counter\n");
	rc = devm_add_action_or_reset(dev, sunxi_dmc_disable_event, dmcfreq->edev);
	if (rc)
		return rc;

	platform_set_drvdata(pdev, dmcfreq);
	dmcfreq->profile.initial_freq = dmcfreq->rate;
	dmcfreq->profile.polling_ms = 100;
	dmcfreq->profile.target = sunxi_dmc_target;
	dmcfreq->profile.get_dev_status = sunxi_get_dev_status;
	dmcfreq->profile.get_cur_freq = sunxi_dmcfreq_get_cur_freq;
	dmcfreq->devfreq = devm_devfreq_add_device(dev, &dmcfreq->profile,
						  governor,
						  &dmcfreq->ondemand_data);
	if (IS_ERR(dmcfreq->devfreq))
		return dev_err_probe(dev, PTR_ERR(dmcfreq->devfreq),
				     "cannot register DMC devfreq\n");
	/* Return to the trained boot clock before the SCP enters standby. */
	dmcfreq->devfreq->suspend_freq = dmcfreq->profile.initial_freq;
	rc = devm_devfreq_register_opp_notifier(dev, dmcfreq->devfreq);
	if (rc)
		return rc;

	/* input boost init */
	rc = of_property_read_u32(np, "input-boost-enable",
			     &dmcfreq->input_boost_enable);
	if (rc) {
		sunxi_err(NULL, "devfreq read input-boost-enable fail\n");
		dmcfreq->input_boost_enable = 0;
	}

	rc = of_property_read_u32(np, "input-boost-time",
			     &dmcfreq->input_boost_time);
	if (rc) {
		sunxi_err(NULL, "devfreq read input-boost-time fail\n");
		dmcfreq->input_boost_time = 500;
	}

	atomic_set(&dmcfreq->input_set_target_max, 0);
	if (dmcfreq->input_boost_enable) {
		sunxi_dmcfreq_boost_init(dmcfreq);
	}

	return 0;
}

static int sunxi_dmcfreq_remove(struct platform_device *pdev)
{
	struct sunxi_dmcfreq *dmcfreq = platform_get_drvdata(pdev);

	if (dmcfreq->boost_workqueue) {
		input_unregister_handler(&dmcfreq->input_handler);
		destroy_workqueue(dmcfreq->boost_workqueue);
		timer_shutdown_sync(&dmcfreq->boost_timer);
	}
	return 0;
}

static __maybe_unused int sunxi_dmcfreq_suspend(struct device *dev)
{
	struct sunxi_dmcfreq *dmcfreq = dev_get_drvdata(dev);
	int ret = 0;

	if (dmcfreq == NULL)
		return 0;

	ret = devfreq_suspend_device(dmcfreq->devfreq);
	if (ret < 0) {
		devfreq_resume_device(dmcfreq->devfreq);
		sunxi_err(dev, "failed to suspend the devfreq devices\n");
		return ret;
	}

	ret = devfreq_event_disable_edev(dmcfreq->edev);
	if (ret < 0) {
		devfreq_resume_device(dmcfreq->devfreq);
		sunxi_err(dev, "failed to disable the devfreq-event devices\n");
		return ret;
	}

	return 0;
}

static __maybe_unused int sunxi_dmcfreq_resume(struct device *dev)
{
	struct sunxi_dmcfreq *dmcfreq = dev_get_drvdata(dev);
	int ret = 0;

	if (dmcfreq == NULL)
		return 0;

	ret = devfreq_event_enable_edev(dmcfreq->edev);
	if (ret < 0) {
		sunxi_err(dev, "failed to enable the devfreq-event devices\n");
		return ret;
	}

	ret = devfreq_resume_device(dmcfreq->devfreq);
	if (ret < 0) {
		sunxi_err(dev, "failed to resume the devfreq devices\n");
		return ret;
	}
	return ret;
}

static SIMPLE_DEV_PM_OPS(sunxi_dmcfreq_pm, sunxi_dmcfreq_suspend,
			 sunxi_dmcfreq_resume);

static struct platform_driver sunxi_dmcfreq_driver = {
	.probe  = sunxi_dmcfreq_probe,
	.remove  = sunxi_dmcfreq_remove,
	.driver = {
		.name = "sunxi-dmcfreq",
		.pm = &sunxi_dmcfreq_pm,
		.of_match_table = sunxi_dmcfreq_match,
	},
};

module_platform_driver(sunxi_dmcfreq_driver);
MODULE_LICENSE("GPL");
MODULE_DESCRIPTION("SUNXI dmcfreq driver");
MODULE_ALIAS("platform:" DRIVER_NAME);
MODULE_AUTHOR("fanqinghua <fanqinghua@allwinnertech.com>");
MODULE_VERSION("1.0.0");
