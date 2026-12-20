// SPDX-License-Identifier: GPL-2.0
/*
 * NB9 kernel driver - gyroscope value modification.
 *
 * Two data paths are covered:
 *   - IIO gyro drivers (iio_push_to_buffers, s16 x/y/z scan buffer)
 *   - input based gyro devices (input_event, ABS_RX/RY/RZ)
 *
 * The userspace floats are converted to Q16.16 fixed point; the kernel
 * must never touch floating point registers.
 */
#include <linux/module.h>
#include <linux/kernel.h>
#include <linux/kprobes.h>
#include <linux/spinlock.h>
#include <linux/string.h>
#include <linux/input.h>
#include <linux/iio/iio.h>
#include <linux/iio/buffer.h>

#include "nb9.h"

static DEFINE_SPINLOCK(nb9_gyro_lock);
static DEFINE_MUTEX(nb9_gyro_mutex);
static bool nb9_gyro_on;
static u32 nb9_gyro_mask;
static s64 nb9_gyro_qx;
static s64 nb9_gyro_qy;
static s64 nb9_gyro_qz;

static bool nb9_iio_probed;
static bool nb9_input_probed;
static bool nb9_gyro_inited;

/* IEEE-754 binary32 bit pattern -> Q16.16 fixed point (no FP in kernel). */
static s64 nb9_f2q16(u32 b)
{
	u32 sign = b >> 31;
	s32 exp = (s32)((b >> 23) & 0xff);
	u32 mant = b & 0x7fffff;
	s64 v;
	int shift;

	if (exp == 0 || exp == 0xff)
		return 0;

	mant |= 0x800000;
	shift = exp - 127 - 23 + 16;

	if (shift >= 0) {
		if (shift > 24)
			v = (s64)mant << 24;
		else
			v = (s64)mant << shift;
	} else {
		if (-shift > 40)
			v = 0;
		else
			v = ((s64)mant) >> (-shift);
	}

	return sign ? -v : v;
}

static s16 nb9_scale_s16(s32 raw, s64 q)
{
	s64 v = ((s64)raw * q) >> 16;

	if (v > 32767)
		v = 32767;
	if (v < -32768)
		v = -32768;
	return (s16)v;
}

static int nb9_scale_int(s32 raw, s64 q)
{
	s64 v = ((s64)raw * q) >> 16;

	if (v > 0x7fffffffLL)
		v = 0x7fffffffLL;
	if (v < -0x80000000LL)
		v = -0x80000000LL;
	return (int)v;
}

static int nb9_iio_pre(struct kprobe *p, struct pt_regs *regs)
{
	struct iio_dev *indio = (struct iio_dev *)regs->regs[0];
	const void *data = (const void *)regs->regs[1];
	const char *name;
	bool on, uncal;
	u32 mask;
	s64 qx, qy, qz;
	unsigned long flags;
	s16 *v;

	if (!indio || !data)
		return 0;

	name = indio->name;
	if (!name || !strstr(name, "gyro"))
		return 0;

	if (indio->scan_bytes < 6)
		return 0;

	uncal = strstr(name, "uncal") != NULL;

	spin_lock_irqsave(&nb9_gyro_lock, flags);
	on = nb9_gyro_on;
	mask = nb9_gyro_mask;
	qx = nb9_gyro_qx;
	qy = nb9_gyro_qy;
	qz = nb9_gyro_qz;
	spin_unlock_irqrestore(&nb9_gyro_lock, flags);

	if (!on)
		return 0;
	if (uncal ? !(mask & GYRO_MASK_UNCAL) : !(mask & GYRO_MASK_GYRO))
		return 0;

	v = (s16 *)data;
	v[0] = nb9_scale_s16(v[0], qx);
	v[1] = nb9_scale_s16(v[1], qy);
	v[2] = nb9_scale_s16(v[2], qz);
	return 0;
}

static int nb9_input_pre(struct kprobe *p, struct pt_regs *regs)
{
	struct input_dev *dev = (struct input_dev *)regs->regs[0];
	unsigned int type = (unsigned int)regs->regs[1];
	unsigned int code = (unsigned int)regs->regs[2];
	int value = (int)regs->regs[3];
	bool on, uncal;
	u32 mask;
	s64 q;
	unsigned long flags;

	if (type != EV_ABS)
		return 0;
	if (code != ABS_RX && code != ABS_RY && code != ABS_RZ)
		return 0;
	if (!dev || !dev->name || !strstr(dev->name, "gyro"))
		return 0;

	uncal = strstr(dev->name, "uncal") != NULL;

	spin_lock_irqsave(&nb9_gyro_lock, flags);
	on = nb9_gyro_on;
	mask = nb9_gyro_mask;
	if (code == ABS_RX)
		q = nb9_gyro_qx;
	else if (code == ABS_RY)
		q = nb9_gyro_qy;
	else
		q = nb9_gyro_qz;
	spin_unlock_irqrestore(&nb9_gyro_lock, flags);

	if (!on)
		return 0;
	if (uncal ? !(mask & GYRO_MASK_UNCAL) : !(mask & GYRO_MASK_GYRO))
		return 0;

	value = nb9_scale_int(value, q);
	regs->regs[3] = (u64)(u32)value;
	return 0;
}

static struct kprobe nb9_iio_kp = {
	.symbol_name = "iio_push_to_buffers",
	.pre_handler = nb9_iio_pre,
};

static struct kprobe nb9_input_kp = {
	.symbol_name = "input_event",
	.pre_handler = nb9_input_pre,
};

long nb9_gyro_cmd(unsigned long arg)
{
	struct nb9_gyro_cmd cfg;
	unsigned long flags;
	int ret = 0;

	if (!nb9_gyro_inited)
		return -EOPNOTSUPP;

	if (copy_from_user(&cfg, (void __user *)arg, sizeof(cfg)))
		return -EFAULT;

	mutex_lock(&nb9_gyro_mutex);

	if (cfg.enable) {
		if (!nb9_iio_probed) {
			ret = register_kprobe(&nb9_iio_kp);
			if (!ret)
				nb9_iio_probed = true;
		}
		if (!nb9_input_probed) {
			ret = register_kprobe(&nb9_input_kp);
			if (!ret)
				nb9_input_probed = true;
		}
		if (!nb9_iio_probed && !nb9_input_probed) {
			mutex_unlock(&nb9_gyro_mutex);
			return -EOPNOTSUPP;
		}

		spin_lock_irqsave(&nb9_gyro_lock, flags);
		nb9_gyro_qx = nb9_f2q16(cfg.x);
		nb9_gyro_qy = nb9_f2q16(cfg.y);
		nb9_gyro_qz = nb9_f2q16(cfg.z);
		nb9_gyro_mask = cfg.type_mask ? cfg.type_mask : GYRO_MASK_ALL;
		nb9_gyro_on = true;
		spin_unlock_irqrestore(&nb9_gyro_lock, flags);
	} else {
		spin_lock_irqsave(&nb9_gyro_lock, flags);
		nb9_gyro_on = false;
		spin_unlock_irqrestore(&nb9_gyro_lock, flags);

		if (nb9_input_probed) {
			unregister_kprobe(&nb9_input_kp);
			nb9_input_probed = false;
		}
	}

	mutex_unlock(&nb9_gyro_mutex);
	return 0;
}

int nb9_gyro_init(void)
{
	if (nb9_gyro_inited)
		return 0;

	nb9_gyro_on = false;
	nb9_gyro_mask = GYRO_MASK_ALL;
	nb9_iio_probed = false;
	nb9_input_probed = false;
	nb9_gyro_inited = true;
	return 0;
}

void nb9_gyro_exit(void)
{
	unsigned long flags;

	if (!nb9_gyro_inited)
		return;

	mutex_lock(&nb9_gyro_mutex);

	spin_lock_irqsave(&nb9_gyro_lock, flags);
	nb9_gyro_on = false;
	spin_unlock_irqrestore(&nb9_gyro_lock, flags);

	if (nb9_iio_probed) {
		unregister_kprobe(&nb9_iio_kp);
		nb9_iio_probed = false;
	}
	if (nb9_input_probed) {
		unregister_kprobe(&nb9_input_kp);
		nb9_input_probed = false;
	}
	nb9_gyro_inited = false;

	mutex_unlock(&nb9_gyro_mutex);
}
