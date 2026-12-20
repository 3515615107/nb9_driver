// SPDX-License-Identifier: GPL-2.0
/*
 * NB9 kernel driver - /proc process hiding.
 *
 * fs/proc/base.c:next_tgid() is the iterator behind /proc readdir.  A
 * kretprobe lets us replace the returned tgid_iter when it points at the
 * process we want to keep out of ps/pidof.  We re-run the iterator with
 * find_ge_pid() from inside the return handler so the rest of the process
 * list is still returned normally.
 */
#include <linux/module.h>
#include <linux/kernel.h>
#include <linux/kprobes.h>
#include <linux/pid.h>
#include <linux/pid_namespace.h>
#include <linux/sched.h>
#include <linux/sched/signal.h>
#include <linux/sched/task.h>
#include <linux/rcupdate.h>

#include "nb9.h"

typedef struct pid *(*nb9_find_ge_pid_t)(int nr, struct pid_namespace *ns);

struct nb9_next_data {
	struct pid_namespace *ns;
	unsigned int tgid;
};

static nb9_find_ge_pid_t nb9_find_ge_pid;
static unsigned int nb9_hidden_tgid;
static bool nb9_hide_registered;
static bool nb9_hide_inited;
static DEFINE_MUTEX(nb9_hide_mutex);

static int nb9_next_entry(struct kretprobe_instance *ri, struct pt_regs *regs)
{
	struct nb9_next_data *d = (struct nb9_next_data *)ri->data;

	d->ns = (struct pid_namespace *)regs->regs[0];
	d->tgid = (unsigned int)regs->regs[1];
	return 0;
}

static __nocfi int nb9_next_ret(struct kretprobe_instance *ri, struct pt_regs *regs)
{
	struct nb9_next_data *d = (struct nb9_next_data *)ri->data;
	struct task_struct *task = (struct task_struct *)regs->regs[1];
	unsigned int hidden = READ_ONCE(nb9_hidden_tgid);
	unsigned int tgid = (unsigned int)regs->regs[0];

	if (!hidden || tgid != hidden || !d->ns)
		return 0;

	if (!nb9_find_ge_pid)
		return 0;

	/* Drop the reference next_tgid() took for the hidden task. */
	if (task)
		put_task_struct(task);

	{
		unsigned int nr = hidden + 1;
		struct task_struct *next = NULL;

		rcu_read_lock();
		for (;;) {
			struct pid *pid = nb9_find_ge_pid((int)nr, d->ns);

			if (!pid)
				break;
			nr = pid_nr_ns(pid, d->ns);
			if (!nr)
				break;
			next = pid_task(pid, PIDTYPE_PID);
			if (next && has_group_leader_pid(next)) {
				get_task_struct(next);
				break;
			}
			nr++;
			if (!nr)
				break;
		}
		rcu_read_unlock();

		regs->regs[0] = (u64)nr;
		regs->regs[1] = (u64)(unsigned long)next;
	}

	return 0;
}

static struct kretprobe nb9_next_krp = {
	.kp.symbol_name = "next_tgid",
	.entry_handler = nb9_next_entry,
	.handler = nb9_next_ret,
	.data_size = sizeof(struct nb9_next_data),
	.maxactive = 64,
};

long nb9_hide_cmd(u32 cmd)
{
	int ret = 0;

	if (!nb9_hide_inited)
		return -EOPNOTSUPP;

	mutex_lock(&nb9_hide_mutex);

	switch (cmd) {
	case OP_CMD_HIDE_PROCESS:
		if (!nb9_find_ge_pid) {
			ret = -EOPNOTSUPP;
			break;
		}
		if (!nb9_hide_registered) {
			ret = register_kretprobe(&nb9_next_krp);
			if (ret) {
				pr_warn("nb9: next_tgid kretprobe failed: %d\n",
					ret);
				break;
			}
			nb9_hide_registered = true;
		}
		WRITE_ONCE(nb9_hidden_tgid,
			   (unsigned int)task_tgid_nr(current));
		break;

	case OP_CMD_RECOVER_PROCESS:
		/*
		 * Keep the kretprobe registered: registering it again after
		 * unregister_kretprobe() fails on this kernel.  The return
		 * handler's fast path is just a READ_ONCE(hidden) check, so
		 * leaving it installed is cheap.
		 */
		WRITE_ONCE(nb9_hidden_tgid, 0);
		break;

	default:
		ret = -ENOTTY;
		break;
	}

	mutex_unlock(&nb9_hide_mutex);
	return ret;
}

int nb9_hide_init(void)
{
	if (nb9_hide_inited)
		return 0;

	nb9_find_ge_pid =
		(nb9_find_ge_pid_t)nb9_kallsyms("find_ge_pid");
	if (!nb9_find_ge_pid)
		pr_warn("nb9: find_ge_pid not found, hide disabled\n");

	WRITE_ONCE(nb9_hidden_tgid, 0);
	nb9_hide_registered = false;
	nb9_hide_inited = true;
	return 0;
}

void nb9_hide_exit(void)
{
	if (!nb9_hide_inited)
		return;

	mutex_lock(&nb9_hide_mutex);
	WRITE_ONCE(nb9_hidden_tgid, 0);
	if (nb9_hide_registered) {
		unregister_kretprobe(&nb9_next_krp);
		nb9_hide_registered = false;
	}
	nb9_hide_inited = false;
	mutex_unlock(&nb9_hide_mutex);
}
