// SPDX-License-Identifier: GPL-2.0
/*
 * NB9 kernel driver - virtual touch injection.
 *
 * If a real multitouch panel is present we feed evdev events through it,
 * otherwise a vIRTUAL input device is registered so Android still sees a
 * proper touchscreen.  Coordinates are given in the resolution passed to
 * OP_CMD_TOUCH_INIT and scaled to the panel's ABS range.
 */
#include <linux/module.h>
#include <linux/kernel.h>
#include <linux/input.h>
#include <linux/input/mt.h>
#include <linux/slab.h>
#include <linux/uaccess.h>
#include <linux/mutex.h>
#include <linux/device.h>
#include <linux/string.h>

#include "nb9.h"

static DEFINE_MUTEX(nb9_touch_mutex);
static struct input_dev *nb9_touch_dev;
static bool nb9_touch_is_virtual;
static bool nb9_touch_ready;
static bool nb9_touch_inited;
static s32 nb9_touch_max_x = 1080;
static s32 nb9_touch_max_y = 2400;
static u16 nb9_touch_active;
static int nb9_touch_tid[NB9_TOUCH_SLOTS];
static int nb9_touch_next_tid = 1;

struct nb9_touch_pick {
	struct input_dev *dev;
	int score;
	struct input_dev *skip;
};

static int nb9_touch_pick_one(struct device *dev, void *data)
{
	struct nb9_touch_pick *pick = data;
	struct input_dev *idev = to_input_dev(dev);
	int score = 0;

	if (!idev || idev == pick->skip || idev->going_away)
		return 0;
	if (!test_bit(EV_ABS, idev->evbit))
		return 0;
	if (!test_bit(ABS_MT_POSITION_X, idev->absbit) ||
	    !test_bit(ABS_MT_POSITION_Y, idev->absbit))
		return 0;

	if (idev->name) {
		const char *n = idev->name;

		if (strstr(n, "touch"))
			score += 4;
		if (strstr(n, "synaptics") || strstr(n, "focaltech") ||
		    strstr(n, "goodix") || strstr(n, "atmel") ||
		    strstr(n, "novatek") || strstr(n, "himax"))
			score += 8;
	}
	if (test_bit(BTN_TOUCH, idev->keybit))
		score += 4;
	if (test_bit(INPUT_PROP_DIRECT, idev->propbit))
		score += 4;
	if (idev->absinfo &&
	    idev->absinfo[ABS_MT_POSITION_X].maximum > 0)
		score += 1;

	if (score > pick->score) {
		if (pick->dev)
			put_device(&pick->dev->dev);
		get_device(&idev->dev);
		pick->dev = idev;
		pick->score = score;
	}
	return 0;
}

static struct input_dev *nb9_find_real_touch(void)
{
	struct nb9_touch_pick pick = {
		.dev = NULL,
		.score = 0,
		.skip = nb9_touch_is_virtual ? nb9_touch_dev : NULL,
	};

	class_for_each_device(&input_class, NULL, &pick, nb9_touch_pick_one);
	return pick.dev;
}

static int nb9_register_virtual_touch(s32 max_x, s32 max_y)
{
	struct input_dev *dev;
	int ret;

	dev = input_allocate_device();
	if (!dev)
		return -ENOMEM;

	dev->name = "nb9_touch";
	dev->phys = "nb9/input0";
	dev->id.bustype = BUS_VIRTUAL;
	dev->id.vendor = 0x1d6b;
	dev->id.product = 0x0104;
	dev->id.version = 0x0100;

	__set_bit(EV_SYN, dev->evbit);
	__set_bit(EV_KEY, dev->evbit);
	__set_bit(EV_ABS, dev->evbit);
	__set_bit(BTN_TOUCH, dev->keybit);
	__set_bit(INPUT_PROP_DIRECT, dev->propbit);

	input_set_abs_params(dev, ABS_X, 0, max_x, 0, 0);
	input_set_abs_params(dev, ABS_Y, 0, max_y, 0, 0);
	input_set_abs_params(dev, ABS_MT_SLOT, 0, NB9_TOUCH_SLOTS - 1, 0, 0);
	input_set_abs_params(dev, ABS_MT_TRACKING_ID, 0, 65535, 0, 0);
	input_set_abs_params(dev, ABS_MT_POSITION_X, 0, max_x, 0, 0);
	input_set_abs_params(dev, ABS_MT_POSITION_Y, 0, max_y, 0, 0);
	input_set_abs_params(dev, ABS_MT_PRESSURE, 0, 255, 0, 0);
	input_set_abs_params(dev, ABS_PRESSURE, 0, 255, 0, 0);

	ret = input_register_device(dev);
	if (ret) {
		input_free_device(dev);
		return ret;
	}

	nb9_touch_dev = dev;
	nb9_touch_is_virtual = true;
	return 0;
}

static void __nb9_touch_drop_device(void)
{
	if (!nb9_touch_dev)
		return;

	if (nb9_touch_is_virtual)
		input_unregister_device(nb9_touch_dev);
	else
		put_device(&nb9_touch_dev->dev);

	nb9_touch_dev = NULL;
	nb9_touch_is_virtual = false;
}

static int __nb9_touch_ensure_device(s32 max_x, s32 max_y)
{
	struct input_dev *real;

	if (nb9_touch_dev) {
		if (!nb9_touch_is_virtual) {
			if (!nb9_touch_dev->going_away)
				return 0;
			__nb9_touch_drop_device();
		} else {
			/* resolution change: recreate virtual device */
			if (nb9_touch_max_x == max_x &&
			    nb9_touch_max_y == max_y &&
			    !nb9_touch_dev->going_away)
				return 0;
			__nb9_touch_drop_device();
		}
	}

	real = nb9_find_real_touch();
	if (real) {
		nb9_touch_dev = real;
		nb9_touch_is_virtual = false;
		return 0;
	}

	return nb9_register_virtual_touch(max_x, max_y);
}

static int nb9_scale_axis(u32 val, s32 in_max, int out_min, int out_max)
{
	s64 v;

	if (in_max <= 0)
		return (int)val;
	if (val > (u32)in_max)
		val = (u32)in_max;
	v = (s64)val * (out_max - out_min) / in_max + out_min;
	return (int)v;
}

static void nb9_touch_scale(struct input_dev *dev, u32 x, u32 y,
			    int *ox, int *oy)
{
	int x_min = 0, x_max = nb9_touch_max_x;
	int y_min = 0, y_max = nb9_touch_max_y;

	if (dev->absinfo) {
		x_min = dev->absinfo[ABS_MT_POSITION_X].minimum;
		x_max = dev->absinfo[ABS_MT_POSITION_X].maximum;
		y_min = dev->absinfo[ABS_MT_POSITION_Y].minimum;
		y_max = dev->absinfo[ABS_MT_POSITION_Y].maximum;
	}

	*ox = nb9_scale_axis(x, nb9_touch_max_x, x_min, x_max);
	*oy = nb9_scale_axis(y, nb9_touch_max_y, y_min, y_max);
}

static void __nb9_touch_release_all(void)
{
	struct input_dev *dev = nb9_touch_dev;
	int slot;

	if (!dev || dev->going_away) {
		nb9_touch_active = 0;
		memset(nb9_touch_tid, 0, sizeof(nb9_touch_tid));
		return;
	}

	for (slot = 0; slot < NB9_TOUCH_SLOTS; slot++) {
		if (!(nb9_touch_active & (1u << slot)))
			continue;
		input_event(dev, EV_ABS, ABS_MT_SLOT, slot);
		input_event(dev, EV_ABS, ABS_MT_TRACKING_ID, -1);
	}
	if (nb9_touch_active)
		input_event(dev, EV_KEY, BTN_TOUCH, 0);
	input_event(dev, EV_SYN, SYN_REPORT, 0);

	nb9_touch_active = 0;
	memset(nb9_touch_tid, 0, sizeof(nb9_touch_tid));
}

static int __nb9_touch_event(struct nb9_touch_event *ev)
{
	struct input_dev *dev = nb9_touch_dev;
	u16 mask = ev->slot_mask & NB9_TOUCH_MASK;
	int x, y;
	int slot;

	if (!dev || !nb9_touch_ready)
		return -ENODEV;
	if (dev->going_away) {
		__nb9_touch_drop_device();
		nb9_touch_ready = false;
		return -ENODEV;
	}
	if (!mask)
		return -EINVAL;

	nb9_touch_scale(dev, ev->x, ev->y, &x, &y);

	switch (ev->command) {
	case NB9_TOUCH_DOWN:
		for (slot = 0; slot < NB9_TOUCH_SLOTS; slot++) {
			if (!(mask & (1u << slot)))
				continue;

			input_event(dev, EV_ABS, ABS_MT_SLOT, slot);
			if (nb9_touch_active & (1u << slot)) {
				input_event(dev, EV_ABS, ABS_MT_POSITION_X, x);
				input_event(dev, EV_ABS, ABS_MT_POSITION_Y, y);
			} else {
				int tid = nb9_touch_next_tid++;

				if (nb9_touch_next_tid > 65535)
					nb9_touch_next_tid = 1;
				nb9_touch_tid[slot] = tid;
				input_event(dev, EV_ABS, ABS_MT_TRACKING_ID, tid);
				input_event(dev, EV_ABS, ABS_MT_POSITION_X, x);
				input_event(dev, EV_ABS, ABS_MT_POSITION_Y, y);
				input_event(dev, EV_ABS, ABS_MT_PRESSURE, 128);
				nb9_touch_active |= (1u << slot);
			}
		}
		input_event(dev, EV_KEY, BTN_TOUCH, 1);
		input_event(dev, EV_ABS, ABS_X, x);
		input_event(dev, EV_ABS, ABS_Y, y);
		input_event(dev, EV_ABS, ABS_PRESSURE, 128);
		break;

	case NB9_TOUCH_MOVE:
		for (slot = 0; slot < NB9_TOUCH_SLOTS; slot++) {
			if (!(mask & (1u << slot)))
				continue;
			if (!(nb9_touch_active & (1u << slot)))
				continue;

			input_event(dev, EV_ABS, ABS_MT_SLOT, slot);
			input_event(dev, EV_ABS, ABS_MT_POSITION_X, x);
			input_event(dev, EV_ABS, ABS_MT_POSITION_Y, y);
		}
		input_event(dev, EV_ABS, ABS_X, x);
		input_event(dev, EV_ABS, ABS_Y, y);
		break;

	case NB9_TOUCH_UP:
		for (slot = 0; slot < NB9_TOUCH_SLOTS; slot++) {
			if (!(mask & (1u << slot)))
				continue;
			if (!(nb9_touch_active & (1u << slot)))
				continue;

			input_event(dev, EV_ABS, ABS_MT_SLOT, slot);
			input_event(dev, EV_ABS, ABS_MT_TRACKING_ID, -1);
			nb9_touch_active &= ~(1u << slot);
		}
		if (!nb9_touch_active) {
			input_event(dev, EV_KEY, BTN_TOUCH, 0);
			input_event(dev, EV_ABS, ABS_PRESSURE, 0);
		}
		break;

	default:
		return -EINVAL;
	}

	input_event(dev, EV_SYN, SYN_REPORT, 0);
	return 0;
}

long nb9_touch_cmd(u32 cmd, unsigned long arg)
{
	struct nb9_touch_event ev;
	struct nb9_touch_init init;
	long ret = 0;

	if (!nb9_touch_inited)
		return -EOPNOTSUPP;

	mutex_lock(&nb9_touch_mutex);

	switch (cmd) {
	case OP_CMD_TOUCH_INIT:
		if (copy_from_user(&init, (void __user *)arg, sizeof(init))) {
			ret = -EFAULT;
			break;
		}
		if (init.max_x > 0)
			nb9_touch_max_x = init.max_x;
		if (init.max_y > 0)
			nb9_touch_max_y = init.max_y;

		__nb9_touch_release_all();
		ret = __nb9_touch_ensure_device(nb9_touch_max_x,
						nb9_touch_max_y);
		nb9_touch_ready = (ret == 0);
		break;

	case OP_CMD_TOUCH_EVENT:
		if (copy_from_user(&ev, (void __user *)arg, sizeof(ev))) {
			ret = -EFAULT;
			break;
		}
		if (ev.command != NB9_TOUCH_DOWN &&
		    ev.command != NB9_TOUCH_MOVE &&
		    ev.command != NB9_TOUCH_UP) {
			ret = -EINVAL;
			break;
		}
		if (!ev.slot_mask || (ev.slot_mask & ~NB9_TOUCH_MASK)) {
			ret = -EINVAL;
			break;
		}
		ret = __nb9_touch_event(&ev);
		break;

	case OP_CMD_TOUCH_DESTROY:
		__nb9_touch_release_all();
		__nb9_touch_drop_device();
		nb9_touch_ready = false;
		break;

	default:
		ret = -ENOTTY;
		break;
	}

	mutex_unlock(&nb9_touch_mutex);
	return ret;
}

int nb9_touch_init(void)
{
	nb9_touch_dev = NULL;
	nb9_touch_is_virtual = false;
	nb9_touch_ready = false;
	nb9_touch_active = 0;
	nb9_touch_next_tid = 1;
	nb9_touch_inited = true;
	memset(nb9_touch_tid, 0, sizeof(nb9_touch_tid));
	return 0;
}

void nb9_touch_exit(void)
{
	if (!nb9_touch_inited)
		return;

	mutex_lock(&nb9_touch_mutex);
	__nb9_touch_release_all();
	__nb9_touch_drop_device();
	nb9_touch_ready = false;
	mutex_unlock(&nb9_touch_mutex);
	nb9_touch_inited = false;
}
