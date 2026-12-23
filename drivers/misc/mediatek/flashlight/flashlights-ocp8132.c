/*
 * Copyright (C) 2015 MediaTek Inc.
 *
 * This program is free software: you can redistribute it and/or modify
 * it under the terms of the GNU General Public License version 2 as
 * published by the Free Software Foundation.
 *
 * This program is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE. See the
 * GNU General Public License for more details.
 */
#define pr_fmt(fmt) KBUILD_MODNAME ": %s: " fmt, __func__
#include <linux/types.h>
#include <linux/init.h>
#include <linux/module.h>
#include <linux/device.h>
#include <linux/platform_device.h>
#include <linux/hrtimer.h>
#include <linux/ktime.h>
#include <linux/kthread.h>
#include <linux/sched.h>
#include <linux/atomic.h>
#include <linux/workqueue.h>
#include <linux/mutex.h>
#include <linux/of.h>
#include <linux/list.h>
#include <linux/delay.h>
#include <linux/pinctrl/consumer.h>
#include "flashlight-core.h"
#include "flashlight-dt.h"
/* define device tree */
/* TODO: modify temp device tree name */
#ifndef CUST_GPIO_DTNAME
#define CUST_GPIO_DTNAME "mediatek,flashlights_ocp8132"
#endif
/* TODO: define driver name */
#define CUST_NAME "flashlights_ocp8132"
/* define registers */
/* TODO: define register */
/* define mutex and work queue */
static DEFINE_MUTEX(cust_mutex);
static struct work_struct cust_work;
/* define pinctrl */
/* TODO: define pinctrl */
#define CUST_GPIO_FLASH 32
#define CUST_GPIO_TORCH 16
#define CUST_GPIO_TIMEOUT 400 /* ms */
#define OCP8132_TORCH_MAX_LEVEL 32
#define OCP8132_PWM_PERIOD_NS 4000000ULL /* 250 Hz, 125 us per step */
#define CUST_CHANNEL_CH1 0
#define CUST_CHANNEL_CH2 1
#define CUST_PINCTRL_PINSTATE_OFF 0
#define CUST_PINCTRL_PINSTATE_ON 1
#define CUST_PINCTRL_PINSTATE_LOW 1
#define CUST_PINCTRL_PINSTATE_HIGH 2
#define CUST_PINCTRL_STATE_EN_HIGH "hw_ch0_high"
#define CUST_PINCTRL_STATE_EN_LOW  "hw_ch0_low"
#define CUST_PINCTRL_STATE_STROBE_HIGH "hw_ch1_high"
#define CUST_PINCTRL_STATE_STROBE_LOW  "hw_ch1_low"
static struct pinctrl *cust_pinctrl;
static struct pinctrl_state *cust_en_high;
static struct pinctrl_state *cust_en_low;
static struct pinctrl_state *cust_strobe_high;
static struct pinctrl_state *cust_strobe_low;
static DEFINE_MUTEX(torch_ctrl_mutex);
static DEFINE_MUTEX(torch_hw_mutex);
static struct hrtimer torch_pwm_timer;
static struct task_struct *torch_pwm_task;
static atomic_t torch_pwm_duty = ATOMIC_INIT(0);
static atomic_t torch_pwm_phase = ATOMIC_INIT(0);
static atomic_t torch_pwm_req = ATOMIC_INIT(-1);
static int torch_last_val;
/* define usage count */
static int use_count;
/* platform data */
struct cust_platform_data {
	int channel_num;
	struct flashlight_device_id *dev_id;
};
static int cust_gpio_level_ch1;
static int cust_gpio_level_ch2;
static int cust_is_charger_ready(void)
{
    return FLASHLIGHT_CHARGER_READY;
}
static int cust_gpio_is_torch(int level)
{
	if ((CUST_PINCTRL_PINSTATE_OFF < level) && (level <= CUST_GPIO_TORCH))
		return 1;
	return 0;
}
static int cust_gpio_is_strobe(int level)
{
	if ((CUST_GPIO_TORCH < level) && (level <= CUST_GPIO_FLASH))
		return 1;
	return 0;
}
static int cust_gpio_verify_level(int level)
{
	if (level < 0)
		level = 0;
	else if (level >= CUST_GPIO_FLASH)
		level = CUST_GPIO_FLASH;
	return level;
}
/******************************************************************************
 * Pinctrl configuration
 *****************************************************************************/
static int cust_pinctrl_init(struct platform_device *pdev)
{
	int ret = 0;
	/* get pinctrl */
	cust_pinctrl = devm_pinctrl_get(&pdev->dev);
	if (IS_ERR(cust_pinctrl)) {
		pr_err("Failed to get flashlight pinctrl.\n");
		ret = PTR_ERR(cust_pinctrl);
		return ret;
	}
	/* Flashlight EN pin initialization */
	cust_en_high = pinctrl_lookup_state(
			cust_pinctrl, CUST_PINCTRL_STATE_EN_HIGH);
	if (IS_ERR(cust_en_high)) {
		pr_err("Failed to init (%s)\n", CUST_PINCTRL_STATE_EN_HIGH);
		ret = PTR_ERR(cust_en_high);
	}
	cust_en_low = pinctrl_lookup_state(
			cust_pinctrl, CUST_PINCTRL_STATE_EN_LOW);
	if (IS_ERR(cust_en_low)) {
		pr_err("Failed to init (%s)\n", CUST_PINCTRL_STATE_EN_LOW);
		ret = PTR_ERR(cust_en_low);
	}
	/* Flashlight STROBE pin initialization */
	cust_strobe_high = pinctrl_lookup_state(
			cust_pinctrl, CUST_PINCTRL_STATE_STROBE_HIGH);
	if (IS_ERR(cust_strobe_high)) {
		pr_err("Failed to init (%s)\n", CUST_PINCTRL_STATE_STROBE_HIGH);
		ret = PTR_ERR(cust_strobe_high);
	}
	cust_strobe_low = pinctrl_lookup_state(
			cust_pinctrl, CUST_PINCTRL_STATE_STROBE_LOW);
	if (IS_ERR(cust_strobe_low)) {
		pr_err("Failed to init (%s)\n", CUST_PINCTRL_STATE_STROBE_LOW);
		ret = PTR_ERR(cust_strobe_low);
	}
	return ret;
}
static int ocp8132_pwm_thread_fn(void *data)
{
	while (!kthread_should_stop()) {
		int req;
		int duty;

		set_current_state(TASK_INTERRUPTIBLE);
		req = atomic_xchg(&torch_pwm_req, -1);
		if (req < 0) {
			if (kthread_should_stop()) {
				__set_current_state(TASK_RUNNING);
				break;
			}
			schedule();
			continue;
		}
		__set_current_state(TASK_RUNNING);

		mutex_lock(&torch_hw_mutex);
		duty = atomic_read(&torch_pwm_duty);
		if (duty > 0 && duty < OCP8132_TORCH_MAX_LEVEL &&
		    !IS_ERR_OR_NULL(cust_pinctrl)) {
			if (req > 0 && !IS_ERR_OR_NULL(cust_en_high))
				pinctrl_select_state(cust_pinctrl, cust_en_high);
			else if (req == 0 && !IS_ERR_OR_NULL(cust_en_low))
				pinctrl_select_state(cust_pinctrl, cust_en_low);
		}
		mutex_unlock(&torch_hw_mutex);
	}
	__set_current_state(TASK_RUNNING);
	return 0;
}

static enum hrtimer_restart ocp8132_pwm_timer_fn(struct hrtimer *timer)
{
	int duty = atomic_read(&torch_pwm_duty);
	int next_on;
	u64 step_ns = OCP8132_PWM_PERIOD_NS / OCP8132_TORCH_MAX_LEVEL;
	u64 delay_ns;

	if (duty <= 0 || duty >= OCP8132_TORCH_MAX_LEVEL)
		return HRTIMER_NORESTART;

	next_on = !atomic_read(&torch_pwm_phase);
	atomic_set(&torch_pwm_phase, next_on);
	atomic_set(&torch_pwm_req, next_on);
	if (torch_pwm_task)
		wake_up_process(torch_pwm_task);

	delay_ns = next_on ? (u64)duty * step_ns
			   : (u64)(OCP8132_TORCH_MAX_LEVEL - duty) * step_ns;
	hrtimer_forward_now(timer, ns_to_ktime(delay_ns));
	return HRTIMER_RESTART;
}

static void ocp8132_pwm_stop(void)
{
	atomic_set(&torch_pwm_duty, 0);
	hrtimer_cancel(&torch_pwm_timer);
	atomic_set(&torch_pwm_req, -1);
	mutex_lock(&torch_hw_mutex);
	mutex_unlock(&torch_hw_mutex);
}

static int cust_pinctrl_set_hw(int pin, int state)
{
	int ret = 0;

	if (IS_ERR_OR_NULL(cust_pinctrl)) {
		pr_err("pinctrl is not available\n");
		return -1;
	}

	mutex_lock(&torch_hw_mutex);
	switch (pin) {
	case CUST_CHANNEL_CH1:
		if (state == CUST_PINCTRL_PINSTATE_OFF &&
				!IS_ERR(cust_en_low) && !IS_ERR(cust_strobe_low)) {
			pinctrl_select_state(cust_pinctrl, cust_en_low);
			pinctrl_select_state(cust_pinctrl, cust_strobe_low);
		} else if (state == CUST_PINCTRL_PINSTATE_ON) {
			if (cust_gpio_is_torch(cust_gpio_level_ch1) &&
				!IS_ERR(cust_en_high) && !IS_ERR(cust_strobe_low)) {
				pinctrl_select_state(cust_pinctrl, cust_strobe_low);
				pinctrl_select_state(cust_pinctrl, cust_en_high);
				pr_debug("torch on\n");
			} else if (cust_gpio_is_strobe(cust_gpio_level_ch1) &&
				!IS_ERR(cust_en_low) && !IS_ERR(cust_strobe_high)) {
				pinctrl_select_state(cust_pinctrl, cust_en_low);
				pinctrl_select_state(cust_pinctrl, cust_strobe_high);
				pr_debug("strobe on\n");
			} else {
				pr_err("level(%d) or pin error\n", cust_gpio_level_ch1);
			}
		} else {
			pr_err("set err, pin(%d) state(%d)\n", pin, state);
		}
		break;
	default:
		pr_err("default set err, pin(%d) state(%d)\n", pin, state);
		break;
	}
	mutex_unlock(&torch_hw_mutex);
	pr_debug("pin(%d) state(%d)\n", pin, state);
	return ret;
}

static int cust_pinctrl_set(int pin, int state)
{
	int ret;

	mutex_lock(&torch_ctrl_mutex);
	ocp8132_pwm_stop();
	ret = cust_pinctrl_set_hw(pin, state);
	if (pin == CUST_CHANNEL_CH1 && state == CUST_PINCTRL_PINSTATE_ON &&
	    cust_gpio_is_torch(cust_gpio_level_ch1))
		torch_last_val = OCP8132_TORCH_MAX_LEVEL;
	else
		torch_last_val = 0;
	mutex_unlock(&torch_ctrl_mutex);
	return ret;
}
/******************************************************************************
 * cust operations
 *****************************************************************************/
/* flashlight enable function */
static int cust_enable(int channel, int enable)
{
	int pin = channel, state = enable;
	/* TODO: wrap enable function */
	return cust_pinctrl_set(pin, state);
}
/* flashlight disable function */
static int cust_disable(int channel, int enable)
{
	int pin = channel, state = enable;
	/* TODO: wrap disable function */
	return cust_pinctrl_set(pin, state);
}
/* set flashlight level */
static int cust_set_level(int channel, int level)
{
	int pin = channel, state = level;
	/* TODO: wrap set level function */
	if (pin == CUST_CHANNEL_CH1) {
		cust_gpio_level_ch1 = state;
	} else if (pin == CUST_CHANNEL_CH2) {
		cust_gpio_level_ch2 = state;
	}
	return 0;
}
/* set flashlight scenario */
static int cust_gpio_set_scenario(int scenario)
{
	return 0;
}
/* flashlight init */
static int cust_init(void)
{
	int pin = 0, state = 0;
	/* TODO: wrap init function */
	return cust_pinctrl_set(pin, state);
}
/* flashlight uninit */
static int cust_uninit(void)
{
	int pin = 0, state = 0;
	/* TODO: wrap uninit function */
	return cust_pinctrl_set(pin, state);
}
/******************************************************************************
 * Timer and work queue
 *****************************************************************************/
static struct hrtimer cust_timer;
static unsigned int cust_timeout_ms;
static void cust_work_disable(struct work_struct *data)
{
	pr_debug("work queue callback\n");
	cust_disable(0, 0);
}
static enum hrtimer_restart cust_timer_func(struct hrtimer *timer)
{
	schedule_work(&cust_work);
	return HRTIMER_NORESTART;
}
/******************************************************************************
 * Flashlight operations
 *****************************************************************************/
static int cust_ioctl(unsigned int cmd, unsigned long arg)
{
	struct flashlight_dev_arg *fl_arg;
	int channel;
	ktime_t ktime;
	unsigned int s;
	unsigned int ns;
	printk("robe_debug: %s run. begin.\n", __func__);
	fl_arg = (struct flashlight_dev_arg *)arg;
	channel = fl_arg->channel;
	switch (cmd) {
	case FLASH_IOC_SET_TIME_OUT_TIME_MS:
		pr_debug("FLASH_IOC_SET_TIME_OUT_TIME_MS(%d): %d\n",
				channel, (int)fl_arg->arg);
		cust_timeout_ms = fl_arg->arg;
		break;
	case FLASH_IOC_SET_DUTY:
		pr_debug("FLASH_IOC_SET_DUTY(%d): %d\n",
				channel, (int)fl_arg->arg);
		cust_set_level(channel, fl_arg->arg);
		break;
	case FLASH_IOC_SET_SCENARIO:
		pr_debug("FLASH_IOC_SET_SCENARIO(%d): %d\n",
				channel, (int)fl_arg->arg);
		cust_gpio_set_scenario(fl_arg->arg);
		break;
	case FLASH_IOC_SET_ONOFF:
		pr_debug("FLASH_IOC_SET_ONOFF(%d): %d\n",
				channel, (int)fl_arg->arg);
		if (fl_arg->arg == 1) {
			if (cust_timeout_ms) {
				s = cust_timeout_ms / 1000;
				ns = cust_timeout_ms % 1000 * 1000000;
				ktime = ktime_set(s, ns);
				hrtimer_start(&cust_timer, ktime,
						HRTIMER_MODE_REL);
			}
			cust_enable(channel, fl_arg->arg);
		} else {
			cust_disable(channel, fl_arg->arg);
			hrtimer_cancel(&cust_timer);
		}
		break;
	case FLASH_IOC_IS_CHARGER_READY:
		pr_debug("FLASH_IOC_IS_CHARGER_READY(%d)\n", channel);
		fl_arg->arg = cust_is_charger_ready();
		pr_debug("FLASH_IOC_IS_CHARGER_READY(%d)\n", fl_arg->arg);
		break;
	case FLASH_IOC_GET_DUTY_NUMBER:
		pr_debug("FLASH_IOC_GET_DUTY_NUMBER(%d)\n", channel);
		fl_arg->arg = CUST_GPIO_FLASH;
		break;
	case FLASH_IOC_GET_MAX_TORCH_DUTY:
		pr_debug("FLASH_IOC_GET_MAX_TORCH_DUTY(%d)\n", channel);
		fl_arg->arg = CUST_GPIO_TORCH;
		break;
	case FLASH_IOC_GET_DUTY_CURRENT:
		fl_arg->arg = cust_gpio_verify_level(fl_arg->arg);
		pr_debug("FLASH_IOC_GET_DUTY_CURRENT(%d): %d\n",
				channel, (int)fl_arg->arg);
		break;
	case FLASH_IOC_GET_HW_TIMEOUT:
		pr_debug("FLASH_IOC_GET_HW_TIMEOUT(%d)\n", channel);
		fl_arg->arg = CUST_GPIO_TIMEOUT;
		break;
	default:
		/*
		pr_info("No such command and arg(%d): (%d, %d)\n",
				channel, _IOC_NR(cmd), (int)fl_arg->arg);
		*/
		return -ENOTTY;
	}
	printk("robe_debug: %s run. end. success.\n", __func__);
	return 0;
}
static int cust_open(void)
{
	/* Move to set driver for saving power */
	return 0;
}
static int cust_release(void)
{
	/* Move to set driver for saving power */
	return 0;
}
static int cust_set_driver(int set)
{
	int ret = 0;
	/* set chip and usage count */
	mutex_lock(&cust_mutex);
	if (set) {
		if (!use_count)
			ret = cust_init();
		use_count++;
		pr_info("Set driver: %d\n", use_count);
	} else {
		use_count--;
		if (!use_count)
			ret = cust_uninit();
		if (use_count < 0)
			use_count = 0;
		pr_info("Unset driver: %d\n", use_count);
	}
	mutex_unlock(&cust_mutex);
	return ret;
}
static ssize_t cust_strobe_store(struct flashlight_arg arg)
{
	cust_set_driver(1);
	cust_set_level(arg.channel, arg.level);
	cust_timeout_ms = 0;
	cust_enable(arg.channel, arg.level);
	msleep(arg.dur);
	cust_disable(arg.channel, arg.level);
	cust_set_driver(0);
	return 0;
}
static struct flashlight_operations cust_ops = {
	cust_open,
	cust_release,
	cust_ioctl,
	cust_strobe_store,
	cust_set_driver
};
/******************************************************************************
 * Platform device and driver
 *****************************************************************************/
static int cust_chip_init(void)
{
	/* NOTE: Chip initialication move to "set driver" for power saving.
	 * cust_init();
	 */
	return 0;
}
static ssize_t mt_cust_gpio_torch_brightness_show(struct device *dev,
					struct device_attribute *attr,
					char *buf)
{
	int val;

	mutex_lock(&torch_ctrl_mutex);
	val = torch_last_val;
	mutex_unlock(&torch_ctrl_mutex);

	return scnprintf(buf, PAGE_SIZE, "%d\n", val);
}
static ssize_t mt_cust_gpio_torch_brightness_store(struct device *dev,
					 struct device_attribute *attr,
					 const char *buf, size_t count)
{
	int value;
	int prev_duty;
	u64 step_ns = OCP8132_PWM_PERIOD_NS / OCP8132_TORCH_MAX_LEVEL;

	if (kstrtoint(buf, 0, &value))
		return -EINVAL;

	if (value < 0)
		value = 0;
	else if (value > OCP8132_TORCH_MAX_LEVEL)
		value = OCP8132_TORCH_MAX_LEVEL;

	pr_debug("value is %d\n", value);

	mutex_lock(&torch_ctrl_mutex);
	prev_duty = atomic_read(&torch_pwm_duty);

	if (value == 0) {
		ocp8132_pwm_stop();
		cust_pinctrl_set_hw(CUST_CHANNEL_CH1, CUST_PINCTRL_PINSTATE_OFF);
	} else if (value >= OCP8132_TORCH_MAX_LEVEL || !torch_pwm_task) {
		ocp8132_pwm_stop();
		cust_set_level(CUST_CHANNEL_CH1, 1);
		cust_pinctrl_set_hw(CUST_CHANNEL_CH1, CUST_PINCTRL_PINSTATE_ON);
	} else if (prev_duty > 0 && prev_duty < OCP8132_TORCH_MAX_LEVEL) {
		atomic_set(&torch_pwm_duty, value);
	} else {
		ocp8132_pwm_stop();
		cust_set_level(CUST_CHANNEL_CH1, 1);
		cust_pinctrl_set_hw(CUST_CHANNEL_CH1, CUST_PINCTRL_PINSTATE_ON);
		atomic_set(&torch_pwm_phase, 1);
		atomic_set(&torch_pwm_duty, value);
		hrtimer_start(&torch_pwm_timer,
			      ns_to_ktime((u64)value * step_ns),
			      HRTIMER_MODE_REL);
	}

	torch_last_val = value;
	mutex_unlock(&torch_ctrl_mutex);

	return count;
}
static DEVICE_ATTR(torch_brightness, 0664, mt_cust_gpio_torch_brightness_show, mt_cust_gpio_torch_brightness_store);
//static DEVICE_ATTR(flash_brightness, 0664, mt6360_flash_brightness_show, mt6360_flash_brightness_store);
static struct attribute *cust_gpio_attributes[] = {
	&dev_attr_torch_brightness.attr,
//	&dev_attr_flash_brightness.attr,
	NULL
};
static struct attribute_group cust_gpio_attribute_group = {
	.attrs = cust_gpio_attributes
};
static int cust_parse_dt(struct device *dev,
		struct cust_platform_data *pdata)
{
	struct device_node *np, *cnp;
	u32 decouple = 0;
	int i = 0;
	printk("robe_debug: %s run. begin.\n", __func__);
	if (!dev || !dev->of_node || !pdata)
		return -ENODEV;
	np = dev->of_node;
	pdata->channel_num = of_get_child_count(np);
	if (!pdata->channel_num) {
		pr_info("Parse no dt, node.\n");
		return 0;
	}
	pr_info("Channel number(%d).\n", pdata->channel_num);
	if (of_property_read_u32(np, "decouple", &decouple))
		pr_info("Parse no dt, decouple.\n");
	pdata->dev_id = devm_kzalloc(dev,
			pdata->channel_num *
			sizeof(struct flashlight_device_id),
			GFP_KERNEL);
	if (!pdata->dev_id)
		return -ENOMEM;
	for_each_child_of_node(np, cnp) {
		if (of_property_read_u32(cnp, "type", &pdata->dev_id[i].type))
			goto err_node_put;
		if (of_property_read_u32(cnp, "ct", &pdata->dev_id[i].ct))
			goto err_node_put;
		if (of_property_read_u32(cnp, "part", &pdata->dev_id[i].part))
			goto err_node_put;
		snprintf(pdata->dev_id[i].name, FLASHLIGHT_NAME_SIZE,
				CUST_NAME);
		pdata->dev_id[i].channel = i;
		pdata->dev_id[i].decouple = decouple;
		pr_info("Parse dt (type,ct,part,name,channel,decouple)=(%d,%d,%d,%s,%d,%d).\n",
				pdata->dev_id[i].type, pdata->dev_id[i].ct,
				pdata->dev_id[i].part, pdata->dev_id[i].name,
				pdata->dev_id[i].channel,
				pdata->dev_id[i].decouple);
		i++;
	}
	printk("robe_debug: %s run. end. success.\n", __func__);
	return 0;
err_node_put:
	of_node_put(cnp);
	return -EINVAL;
}
static int cust_probe(struct platform_device *pdev)
{
	struct cust_platform_data *pdata = dev_get_platdata(&pdev->dev);
	int err;
	int i;

	printk("robe_debug: %s run. begin.\n", __func__);
	pr_info("CHYL Probe start.\n");
	/* init pinctrl */
	if (cust_pinctrl_init(pdev)) {
		pr_err("Failed to init pinctrl.\n");
		err = -EFAULT;
		goto err;
	}
	/* init platform data */
	if (!pdata) {
		pdata = devm_kzalloc(&pdev->dev, sizeof(*pdata), GFP_KERNEL);
		if (!pdata) {
			err = -ENOMEM;
			goto err;
		}
		pdev->dev.platform_data = pdata;
		err = cust_parse_dt(&pdev->dev, pdata);
		if (err)
			goto err;
	}
	/* init work queue */
	INIT_WORK(&cust_work, cust_work_disable);
	/* init timer */
	hrtimer_init(&cust_timer, CLOCK_MONOTONIC, HRTIMER_MODE_REL);
	cust_timer.function = cust_timer_func;
	cust_timeout_ms = 100;
	hrtimer_init(&torch_pwm_timer, CLOCK_MONOTONIC, HRTIMER_MODE_REL);
	torch_pwm_timer.function = ocp8132_pwm_timer_fn;
	torch_pwm_task = kthread_run(ocp8132_pwm_thread_fn, NULL,
				     "ocp8132_pwm");
	if (IS_ERR(torch_pwm_task)) {
		pr_warn("Failed to create ocp8132_pwm kthread, using steady torch\n");
		torch_pwm_task = NULL;
	} else {
		sched_set_fifo(torch_pwm_task);
	}
	/* init chip hw */
	cust_chip_init();
	/* clear usage count */
	use_count = 0;
	/* register flashlight device */
	if (pdata->channel_num) {
		for (i = 0; i < pdata->channel_num; i++)
			if (flashlight_dev_register_by_device_id(
						&pdata->dev_id[i],
						&cust_ops)) {
				err = -EFAULT;
				goto err;
			}
	} else {
		if (flashlight_dev_register(CUST_NAME, &cust_ops)) {
			err = -EFAULT;
			goto err;
		}
	}
	err = sysfs_create_group(&pdev->dev.kobj, &cust_gpio_attribute_group);
	if (err < 0) {
		dev_info(&pdev->dev, "%s error creating sysfs attr files\n",
			 __func__);
	}
	pr_info("CHYL Probe done.\n");
	printk("robe_debug: %s run. end. success.\n", __func__);
	return 0;
err:
	if (torch_pwm_task) {
		kthread_stop(torch_pwm_task);
		torch_pwm_task = NULL;
	}
	return err;
}
static int cust_remove(struct platform_device *pdev)
{
	struct cust_platform_data *pdata = dev_get_platdata(&pdev->dev);
	int i;
	pr_debug("Remove start.\n");
	sysfs_remove_group(&pdev->dev.kobj, &cust_gpio_attribute_group);
	mutex_lock(&torch_ctrl_mutex);
	ocp8132_pwm_stop();
	cust_pinctrl_set_hw(CUST_CHANNEL_CH1, CUST_PINCTRL_PINSTATE_OFF);
	torch_last_val = 0;
	mutex_unlock(&torch_ctrl_mutex);
	if (torch_pwm_task) {
		kthread_stop(torch_pwm_task);
		torch_pwm_task = NULL;
	}
	pdev->dev.platform_data = NULL;
	/* unregister flashlight device */
	if (pdata && pdata->channel_num)
		for (i = 0; i < pdata->channel_num; i++)
			flashlight_dev_unregister_by_device_id(
					&pdata->dev_id[i]);
	else
		flashlight_dev_unregister(CUST_NAME);
	/* flush work queue */
	flush_work(&cust_work);
	pr_debug("Remove done.\n");
	return 0;
}
static void cust_shutdown(struct platform_device *pdev)
{
	mutex_lock(&torch_ctrl_mutex);
	ocp8132_pwm_stop();
	cust_pinctrl_set_hw(CUST_CHANNEL_CH1, CUST_PINCTRL_PINSTATE_OFF);
	torch_last_val = 0;
	mutex_unlock(&torch_ctrl_mutex);
}
#ifdef CONFIG_OF
static const struct of_device_id cust_gpio_of_match[] = {
	{.compatible = CUST_GPIO_DTNAME},
	{},
};
MODULE_DEVICE_TABLE(of, cust_gpio_of_match);
#else
static struct platform_device cust_gpio_platform_device[] = {
	{
		.name = CUST_NAME,
		.id = 0,
		.dev = {}
	},
	{}
};
MODULE_DEVICE_TABLE(platform, cust_gpio_platform_device);
#endif
static struct platform_driver cust_platform_driver = {
	.probe = cust_probe,
	.remove = cust_remove,
	.shutdown = cust_shutdown,
	.driver = {
		.name = CUST_NAME,
		.owner = THIS_MODULE,
#ifdef CONFIG_OF
		.of_match_table = cust_gpio_of_match,
#endif
	},
};
static int __init flashlight_cust_init(void)
{
	int ret;
	printk("robe_debug: %s run. begin.\n", __func__);
	pr_info("CHYL Init start.\n");
#ifndef CONFIG_OF
	ret = platform_device_register(&cust_gpio_platform_device);
	if (ret) {
		pr_err("Failed to register platform device\n");
		return ret;
	}
#endif
	ret = platform_driver_register(&cust_platform_driver);
	if (ret) {
		pr_err("Failed to register platform driver\n");
		return ret;
	}
	pr_info("Init done.\n");
	printk("robe_debug: %s run. end. success.\n", __func__);
	return 0;
}
static void __exit flashlight_cust_exit(void)
{
	pr_debug("Exit start.\n");
	platform_driver_unregister(&cust_platform_driver);
	pr_debug("Exit done.\n");
}
void flashlights_ocp8132_init_robe(void)
{
    printk("robe_debug: %s run. begin.\n", __func__);
    flashlight_cust_init();
    printk("robe_debug: %s run. end.\n", __func__);
    return;
}
EXPORT_SYMBOL(flashlights_ocp8132_init_robe);
void flashlights_ocp8132_exit_robe(void)
{
    printk("robe_debug: %s run. begin.\n", __func__);
    flashlight_cust_exit();
    printk("robe_debug: %s run. end.\n", __func__);
    return;
}
EXPORT_SYMBOL(flashlights_ocp8132_exit_robe);
