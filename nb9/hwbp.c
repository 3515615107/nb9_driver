// SPDX-License-Identifier: GPL-2.0
/*
 * NB9 kernel driver - hardware breakpoints, BRK watchpoints and inline
 * hook emulation.
 *
 * All three facilities are built on top of perf's per-task hardware
 * breakpoint events.  The trick that makes hit-time register rewriting work
 * is that the events use perf_event_output_forward() as their overflow
 * handler: that is also what tells the arm64 breakpoint handler that it has
 * to single-step an execute breakpoint.  A kprobe on
 * perf_event_output_forward() gives us the target pt_regs just before the
 * default handler runs, so we can record the hit, rewrite registers and let
 * the normal single-stepping machinery re-enable the breakpoint.
 */
#include <linux/module.h>
#include <linux/kernel.h>
#include <linux/kprobes.h>
#include <linux/perf_event.h>
#include <linux/hw_breakpoint.h>
#include <linux/slab.h>
#include <linux/uaccess.h>
#include <linux/ktime.h>
#include <linux/spinlock.h>
#include <linux/mutex.h>
#include <linux/list.h>
#include <asm/ptrace.h>

#include "nb9.h"

typedef void (*nb9_fpsimd_fn_t)(struct user_fpsimd_state *state);

struct nb9_bp {
	struct list_head node;
	struct perf_event *event;
	struct task_struct *task;
	pid_t pid;
	u64 addr;
	int type;
	int len;
	bool enabled;
	bool is_hook;

	/* last 16 hits */
	struct nb9_hit_item hits[BRK_MAX_HIT_RECORDS];
	unsigned int hit_head;
	unsigned int hit_count;
	u64 hit_total;

	/* GP/FP register rewriting */
	int gp_cnt;
	int gp_idx[MAX_MODIFY_REGS];
	u64 gp_val[MAX_MODIFY_REGS];
	int fp_cnt;
	int fp_idx[MAX_MODIFY_REGS];
	u64 fp_val[MAX_MODIFY_REGS][2];

	/* hook configuration */
	u32 rot[3];
	u32 stack_rot[STACK_ROT_MAX];
	u32 stack_count;
	u32 stack_offset;
	u64 captured_x0;
	u64 hook_regs[34];

	/* tracking data (accepted, kept per breakpoint) */
	bool tracking_active;
	u64 tracking_addr;
	u32 tracking_x;
	u32 tracking_y;
	u32 tracking_z;
};

static DEFINE_MUTEX(nb9_bp_mutex);
static DEFINE_SPINLOCK(nb9_bp_lock);
static LIST_HEAD(nb9_hwbps);
static LIST_HEAD(nb9_brks);
static LIST_HEAD(nb9_hooks);

static perf_overflow_handler_t nb9_perf_output;
static nb9_fpsimd_fn_t nb9_fpsimd_save;
static nb9_fpsimd_fn_t nb9_fpsimd_load;
static bool nb9_perf_ready;
static bool nb9_perf_stepping_ok;
static bool nb9_hw_inited;

/* ------------------------------------------------------------------ */
/* perf_event_output_forward() interception                            */
/* ------------------------------------------------------------------ */
static struct nb9_bp *nb9_lookup_event_locked(struct perf_event *event)
{
	struct nb9_bp *bp;
	struct list_head *lists[] = { &nb9_hwbps, &nb9_brks, &nb9_hooks };
	int i;

	for (i = 0; i < ARRAY_SIZE(lists); i++) {
		list_for_each_entry(bp, lists[i], node) {
			if (bp->event == event)
				return bp;
		}
	}
	return NULL;
}

static void nb9_fill_regs(struct nb9_regs_info *ri,
			  const struct pt_regs *regs)
{
	int i;

	for (i = 0; i < 31; i++)
		ri->regs[i] = regs->regs[i];
	ri->sp = regs->sp;
	ri->pc = regs->pc;
	ri->pstate = regs->pstate;
}

static __nocfi void nb9_fp_write(int idx, u64 lo, u64 hi)
{
	struct user_fpsimd_state st;

	if (!nb9_fpsimd_save || !nb9_fpsimd_load)
		return;
	if (idx < 0 || idx >= 32)
		return;

	nb9_fpsimd_save(&st);
	st.vregs[idx] = ((__uint128_t)hi << 64) | (__uint128_t)lo;
	nb9_fpsimd_load(&st);
}

static void nb9_apply_regs(struct nb9_bp *bp, struct pt_regs *regs)
{
	int i;

	for (i = 0; i < bp->gp_cnt; i++) {
		int idx = bp->gp_idx[i];

		if (idx >= 0 && idx <= 30)
			regs->regs[idx] = bp->gp_val[i];
		else if (idx == 31)
			regs->sp = bp->gp_val[i];
		else if (idx == 32)
			regs->pc = bp->gp_val[i];
		else if (idx == 33)
			regs->pstate = bp->gp_val[i];
	}

	for (i = 0; i < bp->fp_cnt; i++)
		nb9_fp_write(bp->fp_idx[i], bp->fp_val[i][0],
			     bp->fp_val[i][1]);
}

static void nb9_apply_hook(struct nb9_bp *bp, struct pt_regs *regs)
{
	u32 mode = bp->rot[2];
	u32 i;

	if (mode != 4)
		return;

	for (i = 0; i + 2 < bp->stack_count; i += 3) {
		u32 idx = bp->stack_rot[i];
		u32 val = bp->stack_rot[i + 1];
		u32 width = bp->stack_rot[i + 2];

		if (idx <= 30) {
			regs->regs[idx] = (width == 1) ? (u64)val : (u64)val;
		} else if (idx == 31) {
			regs->sp = val;
		} else if (idx >= 32 && idx < 64) {
			nb9_fp_write((int)(idx - 32), val, 0);
		}
	}
}

static void nb9_process_hit(struct nb9_bp *bp, struct pt_regs *regs)
{
	struct nb9_hit_item *h;
	u64 trigger = bp->addr;

	if (bp->event)
		trigger = counter_arch_bp(bp->event)->trigger;

	h = &bp->hits[bp->hit_head % BRK_MAX_HIT_RECORDS];
	memset(h, 0, sizeof(*h));
	h->task_id = task_pid_nr(current);
	h->hit_addr = trigger;
	h->hit_time = ktime_get_ns();
	nb9_fill_regs(&h->regs_info, regs);

	bp->hit_head++;
	if (bp->hit_count < BRK_MAX_HIT_RECORDS)
		bp->hit_count++;
	bp->hit_total++;

	if (bp->is_hook) {
		memcpy(bp->hook_regs, regs->regs, sizeof(regs->regs));
		bp->hook_regs[31] = regs->sp;
		bp->hook_regs[32] = regs->pc;
		bp->hook_regs[33] = regs->pstate;
		bp->captured_x0 = regs->regs[0];
		nb9_apply_hook(bp, regs);
	}

	nb9_apply_regs(bp, regs);
}

static int nb9_perf_pre(struct kprobe *p, struct pt_regs *regs)
{
	struct perf_event *event;
	struct pt_regs *target_regs;
	struct nb9_bp *bp;
	unsigned long flags;

	if (!nb9_perf_ready)
		return 0;

	/* perf_event_output_forward(event, data, regs) */
	event = (struct perf_event *)regs->regs[0];
	target_regs = (struct pt_regs *)regs->regs[2];
	if (!event || !target_regs)
		return 0;

	if (!spin_trylock_irqsave(&nb9_bp_lock, flags))
		return 0;

	bp = nb9_lookup_event_locked(event);
	if (bp)
		nb9_process_hit(bp, target_regs);

	spin_unlock_irqrestore(&nb9_bp_lock, flags);
	return 0;
}

static struct kprobe nb9_perf_kp = {
	.symbol_name = "perf_event_output_forward",
	.pre_handler = nb9_perf_pre,
};

/* ------------------------------------------------------------------ */
/* event creation / destruction                                        */
/* ------------------------------------------------------------------ */
static int nb9_perf_probe_ensure(void)
{
	unsigned long jt;
	int ret;

	if (nb9_perf_ready)
		return nb9_perf_output ? 0 : -EOPNOTSUPP;

	ret = register_kprobe(&nb9_perf_kp);
	if (ret) {
		pr_err("nb9: perf_event_output_forward kprobe failed: %d\n",
		       ret);
		nb9_perf_ready = false;
		nb9_perf_output = NULL;
		return -EOPNOTSUPP;
	}

	/*
	 * On CFI kernels the address the rest of the kernel uses for
	 * perf_event_output_forward() is its CFI jump table entry, not
	 * the function body.  breakpoint_handler() compares
	 * event->overflow_handler against exactly that address to decide
	 * whether it has to single-step an execute breakpoint.
	 */
	jt = nb9_kallsyms("perf_event_output_forward.cfi_jt");
	if (!jt) {
		pr_err("nb9: perf_event_output_forward.cfi_jt missing\n");
		unregister_kprobe(&nb9_perf_kp);
		nb9_perf_ready = false;
		nb9_perf_output = NULL;
		return -EOPNOTSUPP;
	}

	nb9_perf_output = (perf_overflow_handler_t)jt;
	nb9_perf_stepping_ok = true;
	nb9_perf_ready = true;
	return 0;
}

static struct nb9_bp *nb9_bp_create(pid_t pid, u64 addr, int type, int len,
				    bool is_hook)
{
	struct nb9_bp *bp;
	struct task_struct *task;
	struct perf_event_attr attr;
	struct perf_event *event;
	int ret;

	ret = nb9_perf_probe_ensure();
	if (ret)
		return ERR_PTR(ret);
	if (type == HW_BREAKPOINT_X && !nb9_perf_stepping_ok)
		return ERR_PTR(-EOPNOTSUPP);

	task = nb9_get_task(pid);
	if (!task)
		return ERR_PTR(-ESRCH);

	hw_breakpoint_init(&attr);
	attr.bp_addr = addr;
	attr.bp_type = type;
	attr.bp_len = len;
	attr.disabled = 1;
	attr.exclude_kernel = 1;
	attr.exclude_user = 0;

	event = perf_event_create_kernel_counter(&attr, -1, task,
						 nb9_perf_output, NULL);
	if (IS_ERR(event)) {
		struct nb9_bp *ret = ERR_CAST(event);

		put_task_struct(task);
		return ret;
	}

	bp = kzalloc(sizeof(*bp), GFP_KERNEL);
	if (!bp) {
		perf_event_release_kernel(event);
		put_task_struct(task);
		return ERR_PTR(-ENOMEM);
	}

	INIT_LIST_HEAD(&bp->node);
	bp->event = event;
	bp->task = task;
	bp->pid = pid;
	bp->addr = addr;
	bp->type = type;
	bp->len = len;
	bp->is_hook = is_hook;
	return bp;
}

static void nb9_bp_destroy(struct nb9_bp *bp)
{
	if (bp->event)
		perf_event_release_kernel(bp->event);
	if (bp->task)
		put_task_struct(bp->task);
	kfree(bp);
}

static void nb9_bp_add_to_list(struct nb9_bp *bp, struct list_head *list)
{
	unsigned long flags;

	spin_lock_irqsave(&nb9_bp_lock, flags);
	list_add_tail(&bp->node, list);
	spin_unlock_irqrestore(&nb9_bp_lock, flags);

	perf_event_enable(bp->event);
	bp->enabled = true;
}

static void nb9_bp_remove_locked(struct nb9_bp *bp)
{
	unsigned long flags;

	spin_lock_irqsave(&nb9_bp_lock, flags);
	list_del(&bp->node);
	spin_unlock_irqrestore(&nb9_bp_lock, flags);

	perf_event_disable(bp->event);
	bp->enabled = false;
	nb9_bp_destroy(bp);
}

static void nb9_bp_remove_all_locked(struct list_head *list)
{
	struct nb9_bp *bp, *tmp;

	list_for_each_entry_safe(bp, tmp, list, node)
		nb9_bp_remove_locked(bp);
}

static void nb9_bp_remove_all(struct list_head *list)
{
	mutex_lock(&nb9_bp_mutex);
	nb9_bp_remove_all_locked(list);
	mutex_unlock(&nb9_bp_mutex);
}

static struct nb9_bp *nb9_find_bp(struct list_head *list, pid_t pid, u64 addr)
{
	struct nb9_bp *bp;

	list_for_each_entry(bp, list, node) {
		if (bp->pid == pid && bp->addr == addr)
			return bp;
	}
	return NULL;
}

static void nb9_apply_info(struct nb9_bp *bp,
			   const struct nb9_hw_bp_info *info)
{
	int i;

	bp->gp_cnt = 0;
	if (info->is_write_gp_regs) {
		int n = info->gp_reg_count;

		if (n > MAX_MODIFY_REGS)
			n = MAX_MODIFY_REGS;
		if (n < 0)
			n = 0;
		for (i = 0; i < n; i++) {
			bp->gp_idx[i] = info->gp_reg_indices[i];
			bp->gp_val[i] = info->gp_reg_values[i];
		}
		bp->gp_cnt = n;
	}

	bp->fp_cnt = 0;
	if (info->is_write_fp_regs) {
		int n = info->fp_reg_count;

		if (n > MAX_MODIFY_REGS)
			n = MAX_MODIFY_REGS;
		if (n < 0)
			n = 0;
		for (i = 0; i < n; i++) {
			bp->fp_idx[i] = info->fp_reg_indices[i];
			bp->fp_val[i][0] = info->fp_reg_values[i][0];
			bp->fp_val[i][1] = info->fp_reg_values[i][1];
		}
		bp->fp_cnt = n;
	}
}

static void nb9_apply_info_locked(struct nb9_bp *bp,
				  const struct nb9_hw_bp_info *info)
{
	unsigned long flags;

	spin_lock_irqsave(&nb9_bp_lock, flags);
	nb9_apply_info(bp, info);
	spin_unlock_irqrestore(&nb9_bp_lock, flags);
}

static bool nb9_info_valid(const struct nb9_hw_bp_info *info, bool is_hook)
{
	if (info->pid <= 0 || !info->addr)
		return false;
	if (info->type == HW_BP_TYPE_X) {
		if (info->len != 4 || (info->addr & 0x3))
			return false;
	} else {
		if (is_hook)
			return false;
		if (info->type != HW_BP_TYPE_R && info->type != HW_BP_TYPE_W &&
		    info->type != HW_BP_TYPE_RW)
			return false;
		if (info->len != 1 && info->len != 2 &&
		    info->len != 4 && info->len != 8)
			return false;
		if (info->addr & (u64)(info->len - 1))
			return false;
	}
	return true;
}

/* ------------------------------------------------------------------ */
/* command implementations                                             */
/* ------------------------------------------------------------------ */
static long nb9_hw_add(struct list_head *list, unsigned long arg, bool is_hook)
{
	struct nb9_hw_bp_info info;
	struct nb9_bp *bp;
	long ret = 0;

	if (copy_from_user(&info, (void __user *)arg, sizeof(info)))
		return -EFAULT;
	if (!nb9_info_valid(&info, is_hook))
		return -EINVAL;

	mutex_lock(&nb9_bp_mutex);

	bp = nb9_find_bp(list, info.pid, info.addr);
	if (bp) {
		nb9_apply_info_locked(bp, &info);
		if (!bp->enabled) {
			perf_event_enable(bp->event);
			bp->enabled = true;
		}
		mutex_unlock(&nb9_bp_mutex);
		return 0;
	}

	bp = nb9_bp_create(info.pid, info.addr, info.type, info.len, is_hook);
	if (IS_ERR(bp)) {
		ret = PTR_ERR(bp);
		mutex_unlock(&nb9_bp_mutex);
		return ret;
	}

	nb9_apply_info(bp, &info);
	nb9_bp_add_to_list(bp, list);
	mutex_unlock(&nb9_bp_mutex);
	return 0;
}

static long nb9_hw_get_hits(struct list_head *list, unsigned long arg)
{
	struct nb9_hit_args args;
	struct nb9_hit_item *items;
	struct nb9_bp *bp;
	unsigned long flags;
	unsigned int n, copied, start;
	int i;
	long ret = 0;

	if (copy_from_user(&args, (void __user *)arg, sizeof(args)))
		return -EFAULT;
	if (!args.out_buf || args.out_len <= 0)
		return -EINVAL;
	if (args.out_len > BRK_MAX_HIT_RECORDS)
		args.out_len = BRK_MAX_HIT_RECORDS;
	if (args.pid <= 0)
		return -EINVAL;

	items = kvmalloc(array_size(args.out_len, sizeof(*items)),
			 GFP_KERNEL);
	if (!items)
		return -ENOMEM;

	mutex_lock(&nb9_bp_mutex);
	spin_lock_irqsave(&nb9_bp_lock, flags);

	if (args.addr) {
		bp = nb9_find_bp(list, args.pid, args.addr);
	} else {
		bp = NULL;
		{
			struct nb9_bp *it;

			list_for_each_entry(it, list, node) {
				if (it->pid == args.pid) {
					bp = it;
					break;
				}
			}
		}
	}
	if (!bp) {
		spin_unlock_irqrestore(&nb9_bp_lock, flags);
		mutex_unlock(&nb9_bp_mutex);
		kvfree(items);
		return -ENOENT;
	}

	n = bp->hit_count;
	if (n > (unsigned int)args.out_len)
		n = args.out_len;
	start = (bp->hit_head + BRK_MAX_HIT_RECORDS - bp->hit_count) %
		BRK_MAX_HIT_RECORDS;
	for (i = 0; i < (int)n; i++)
		items[i] = bp->hits[(start + i) % BRK_MAX_HIT_RECORDS];
	copied = n;

	spin_unlock_irqrestore(&nb9_bp_lock, flags);
	mutex_unlock(&nb9_bp_mutex);

	args.real_count = copied;
	if (copied && copy_to_user((void __user *)(unsigned long)args.out_buf,
				   items, copied * sizeof(*items))) {
		ret = -EFAULT;
		goto out;
	}
	if (copy_to_user((void __user *)arg, &args, sizeof(args)))
		ret = -EFAULT;

out:
	kvfree(items);
	return ret;
}

static long nb9_hw_enable(struct list_head *list, unsigned long arg)
{
	struct nb9_hw_bp_info info;
	struct nb9_bp *bp;
	long ret = 0;

	if (copy_from_user(&info, (void __user *)arg, sizeof(info)))
		return -EFAULT;
	if (!nb9_info_valid(&info, false))
		return -EINVAL;

	mutex_lock(&nb9_bp_mutex);
	bp = nb9_find_bp(list, info.pid, info.addr);
	if (!bp) {
		ret = -ENOENT;
		goto out;
	}
	nb9_apply_info_locked(bp, &info);
	if (!bp->enabled) {
		perf_event_enable(bp->event);
		bp->enabled = true;
	}
out:
	mutex_unlock(&nb9_bp_mutex);
	return ret;
}

static long nb9_hw_disable(struct list_head *list, unsigned long arg)
{
	struct nb9_hw_bp_info info;
	struct nb9_bp *bp;
	long ret = 0;

	if (copy_from_user(&info, (void __user *)arg, sizeof(info)))
		return -EFAULT;
	if (info.pid <= 0 || !info.addr)
		return -EINVAL;

	mutex_lock(&nb9_bp_mutex);
	bp = nb9_find_bp(list, info.pid, info.addr);
	if (!bp) {
		ret = -ENOENT;
		goto out;
	}
	if (bp->enabled) {
		perf_event_disable(bp->event);
		bp->enabled = false;
	}
out:
	mutex_unlock(&nb9_bp_mutex);
	return ret;
}

static long nb9_hw_clear(struct list_head *list)
{
	nb9_bp_remove_all(list);
	return 0;
}

static long nb9_tracking_update(unsigned long arg)
{
	struct nb9_tracking_data td;
	struct nb9_bp *bp = NULL;
	unsigned long flags;

	if (copy_from_user(&td, (void __user *)arg, sizeof(td)))
		return -EFAULT;

	spin_lock_irqsave(&nb9_bp_lock, flags);
	{
		struct nb9_bp *it;

		list_for_each_entry(it, &nb9_hwbps, node) {
			if (it->addr == td.bp_addr) {
				bp = it;
				break;
			}
		}
	}
	if (bp) {
		bp->tracking_active = td.is_active;
		bp->tracking_addr = td.bp_addr;
		bp->tracking_x = td.x;
		bp->tracking_y = td.y;
		bp->tracking_z = td.z;
	}
	spin_unlock_irqrestore(&nb9_bp_lock, flags);
	return 0;
}

/* hook -------------------------------------------------------------- */
static long nb9_hook_attach(unsigned long arg)
{
	struct nb9_hook_attach ha;
	struct nb9_bp *bp;
	long ret = 0;

	if (copy_from_user(&ha, (void __user *)arg, sizeof(ha)))
		return -EFAULT;
	if (ha.pid <= 0 || !ha.target_addr || (ha.target_addr & 3))
		return -EINVAL;

	mutex_lock(&nb9_bp_mutex);

	nb9_bp_remove_all_locked(&nb9_hooks);

	bp = nb9_bp_create(ha.pid, ha.target_addr, HW_BP_TYPE_X, 4, true);
	if (IS_ERR(bp)) {
		ret = PTR_ERR(bp);
		goto out;
	}
	bp->rot[2] = 0;
	nb9_bp_add_to_list(bp, &nb9_hooks);

out:
	mutex_unlock(&nb9_bp_mutex);
	return ret;
}

static long nb9_hook_detach(void)
{
	nb9_bp_remove_all(&nb9_hooks);
	return 0;
}

static long nb9_hook_set_rot(unsigned long arg)
{
	struct nb9_hook_set_rot cfg;
	struct nb9_bp *bp;
	unsigned long flags;
	long ret = 0;

	if (copy_from_user(&cfg, (void __user *)arg, sizeof(cfg)))
		return -EFAULT;
	if (cfg.stack_count > STACK_ROT_MAX)
		return -EINVAL;

	spin_lock_irqsave(&nb9_bp_lock, flags);
	if (list_empty(&nb9_hooks)) {
		ret = -ENOENT;
	} else {
		bp = list_first_entry(&nb9_hooks, struct nb9_bp, node);
		memcpy(bp->rot, cfg.rot, sizeof(bp->rot));
		memcpy(bp->stack_rot, cfg.stack_rot, sizeof(bp->stack_rot));
		bp->stack_count = cfg.stack_count;
		bp->stack_offset = cfg.stack_offset;
	}
	spin_unlock_irqrestore(&nb9_bp_lock, flags);
	return ret;
}

static long nb9_hook_status(unsigned long arg)
{
	struct nb9_hook_status st;
	struct nb9_bp *bp;
	unsigned long flags;

	memset(&st, 0, sizeof(st));

	spin_lock_irqsave(&nb9_bp_lock, flags);
	if (!list_empty(&nb9_hooks)) {
		bp = list_first_entry(&nb9_hooks, struct nb9_bp, node);
		st.active = 1;
		st.armed = bp->enabled ? 1 : 0;
		st.pid = bp->pid;
		st.vaddr = bp->addr;
		st.target_addr = bp->addr;
		memcpy(st.rot, bp->rot, sizeof(st.rot));
		memcpy(st.stack_rot, bp->stack_rot, sizeof(st.stack_rot));
		st.stack_count = bp->stack_count;
		st.stack_offset = bp->stack_offset;
		st.hit_count = bp->hit_total;
		st.captured_x0 = bp->captured_x0;
	}
	spin_unlock_irqrestore(&nb9_bp_lock, flags);

	if (copy_to_user((void __user *)arg, &st, sizeof(st)))
		return -EFAULT;
	return 0;
}

static long nb9_hook_readreg(unsigned long arg)
{
	struct nb9_hook_read_reg rr;
	struct nb9_bp *bp;
	unsigned long flags;
	long ret = 0;

	if (copy_from_user(&rr, (void __user *)arg, sizeof(rr)))
		return -EFAULT;

	spin_lock_irqsave(&nb9_bp_lock, flags);
	if (list_empty(&nb9_hooks)) {
		ret = -ENOENT;
	} else {
		bp = list_first_entry(&nb9_hooks, struct nb9_bp, node);
		if (rr.reg_idx >= ARRAY_SIZE(bp->hook_regs)) {
			ret = -EINVAL;
		} else {
			rr.value = bp->hook_regs[rr.reg_idx];
			rr.hit_count = bp->hit_total;
		}
	}
	spin_unlock_irqrestore(&nb9_bp_lock, flags);

	if (ret)
		return ret;
	if (copy_to_user((void __user *)arg, &rr, sizeof(rr)))
		return -EFAULT;
	return 0;
}

/* ------------------------------------------------------------------ */
/* dispatcher                                                          */
/* ------------------------------------------------------------------ */
long nb9_hw_cmd(u32 cmd, unsigned long arg)
{
	/*
	 * Probe() uses HOOK_STATUS; keep it working even when the hwbp
	 * subsystem was disabled at load time.  The lists are statically
	 * initialized, so the status path is safe.
	 */
	if (!nb9_hw_inited && cmd != OP_CMD_HOOK_STATUS)
		return -EOPNOTSUPP;

	switch (cmd) {
	case OP_CMD_HWBP_ADD:
		return nb9_hw_add(&nb9_hwbps, arg, false);
	case OP_CMD_HWBP_GET_HITS:
		return nb9_hw_get_hits(&nb9_hwbps, arg);
	case OP_CMD_HWBP_ENABLE:
		return nb9_hw_enable(&nb9_hwbps, arg);
	case OP_CMD_HWBP_CLEAR:
		return nb9_hw_clear(&nb9_hwbps);
	case OP_CMD_HWBP_DISABLE:
		return nb9_hw_disable(&nb9_hwbps, arg);

	case OP_CMD_BRK_ADD:
		return nb9_hw_add(&nb9_brks, arg, false);
	case OP_CMD_BRK_GET_HITS:
		return nb9_hw_get_hits(&nb9_brks, arg);
	case OP_CMD_BRK_ENABLE:
		return nb9_hw_enable(&nb9_brks, arg);
	case OP_CMD_BRK_CLEAR:
		return nb9_hw_clear(&nb9_brks);
	case OP_CMD_BRK_DISABLE:
		return nb9_hw_disable(&nb9_brks, arg);
	case OP_CMD_BRK_UPDATE_TRACKING:
	case OP_CMD_UPDATE_TRACKING:
		return nb9_tracking_update(arg);

	case OP_CMD_HOOK_ATTACH:
		return nb9_hook_attach(arg);
	case OP_CMD_HOOK_DETACH:
		return nb9_hook_detach();
	case OP_CMD_HOOK_SET_ROT:
		return nb9_hook_set_rot(arg);
	case OP_CMD_HOOK_STATUS:
		return nb9_hook_status(arg);
	case OP_CMD_HOOK_READREG:
		return nb9_hook_readreg(arg);

	default:
		return -ENOTTY;
	}
}

/* ------------------------------------------------------------------ */
/* lifecycle                                                           */
/* ------------------------------------------------------------------ */
int nb9_hw_init(void)
{
	if (nb9_hw_inited)
		return 0;

	INIT_LIST_HEAD(&nb9_hwbps);
	INIT_LIST_HEAD(&nb9_brks);
	INIT_LIST_HEAD(&nb9_hooks);

	nb9_fpsimd_save =
		(nb9_fpsimd_fn_t)nb9_kallsyms("fpsimd_save_state");
	nb9_fpsimd_load =
		(nb9_fpsimd_fn_t)nb9_kallsyms("fpsimd_load_state");

	/*
	 * The perf overflow kprobe is registered lazily on the first
	 * breakpoint request; loading the module alone must not touch
	 * perf_event_output_forward(), which can be called from NMI.
	 */
	nb9_hw_inited = true;
	return 0;
}

void nb9_hw_exit(void)
{
	if (!nb9_hw_inited)
		return;

	nb9_bp_remove_all(&nb9_hooks);
	nb9_bp_remove_all(&nb9_hwbps);
	nb9_bp_remove_all(&nb9_brks);

	if (nb9_perf_ready) {
		unregister_kprobe(&nb9_perf_kp);
		nb9_perf_ready = false;
		nb9_perf_output = NULL;
	}

	nb9_hw_inited = false;
}
