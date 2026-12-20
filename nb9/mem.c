// SPDX-License-Identifier: GPL-2.0
/*
 * NB9 kernel driver - process memory access, module base and pid lookup.
 */
#include <linux/module.h>
#include <linux/kernel.h>
#include <linux/sched.h>
#include <linux/sched/signal.h>
#include <linux/sched/task.h>
#include <linux/mm.h>
#include <linux/sched/mm.h>
#include <linux/slab.h>
#include <linux/uaccess.h>
#include <linux/pid.h>
#include <linux/fs.h>
#include <linux/dcache.h>
#include <linux/mmap_lock.h>

#include "nb9.h"

#define NB9_MAX_XFER (16u * 1024u * 1024u)
#define NB9_MAX_BASES 64

static long nb9_copy_mem(s32 pid, u64 addr, u64 ubuf, u64 size, bool write)
{
	struct task_struct *task;
	void *kbuf;
	long ret;

	if (!pid || !addr || !ubuf || !size || size > NB9_MAX_XFER)
		return -EINVAL;

	task = nb9_get_task(pid);
	if (!task)
		return -ESRCH;

	kbuf = kvmalloc((size_t)size, GFP_KERNEL);
	if (!kbuf) {
		put_task_struct(task);
		return -ENOMEM;
	}

	if (write) {
		if (copy_from_user(kbuf, (void __user *)(unsigned long)ubuf,
				   (size_t)size)) {
			ret = -EFAULT;
			goto out;
		}
		ret = access_process_vm(task, (unsigned long)addr, kbuf,
					(int)size, FOLL_FORCE | FOLL_WRITE);
		if (ret >= 0 && ret != (int)size)
			ret = -EFAULT;
		else if (ret >= 0)
			ret = 0;
	} else {
		ret = access_process_vm(task, (unsigned long)addr, kbuf,
					(int)size, FOLL_FORCE);
		if (ret > 0) {
			if (copy_to_user((void __user *)(unsigned long)ubuf,
					 kbuf, (size_t)ret))
				ret = -EFAULT;
			else if (ret != (int)size)
				ret = -EFAULT;
			else
				ret = 0;
		} else if (ret == 0) {
			ret = -EFAULT;
		}
	}

out:
	kvfree(kbuf);
	put_task_struct(task);
	return ret;
}

static bool nb9_name_eq(const char *name, const char *target)
{
	if (!name || !target)
		return false;
	return strcmp(name, target) == 0;
}

static int nb9_collect_bases(struct mm_struct *mm, const char *name,
			     u64 *bases, int max)
{
	struct vm_area_struct *vma;
	int n = 0;

	for (vma = mm->mmap; vma; vma = vma->vm_next) {
		struct file *file = vma->vm_file;
		const char *dname;
		u64 base;

		if (!file)
			continue;

		dname = file->f_path.dentry->d_name.name;
		if (!nb9_name_eq(dname, name))
			continue;

		if ((u64)vma->vm_pgoff > ((u64)vma->vm_start >> PAGE_SHIFT))
			continue;
		base = (u64)vma->vm_start -
		       ((u64)vma->vm_pgoff << PAGE_SHIFT);

		if (n < max) {
			int i;
			bool dup = false;

			for (i = 0; i < n; i++) {
				if (bases[i] == base) {
					dup = true;
					break;
				}
			}
			if (!dup) {
				int j = n;
				while (j > 0 && bases[j - 1] > base) {
					bases[j] = bases[j - 1];
					j--;
				}
				bases[j] = base;
				n++;
			}
		}
	}
	return n;
}

static long nb9_module_base(unsigned long arg)
{
	struct nb9_module_base mb;
	struct task_struct *task;
	struct mm_struct *mm;
	char name[256];
	u64 bases[NB9_MAX_BASES];
	int n;
	long ret;

	if (copy_from_user(&mb, (void __user *)arg, sizeof(mb)))
		return -EFAULT;
	if (!mb.pid || !mb.name)
		return -EINVAL;

	if (strncpy_from_user(name, (const char __user *)(unsigned long)mb.name,
			      sizeof(name) - 1) < 0)
		return -EFAULT;
	name[sizeof(name) - 1] = '\0';
	if (!name[0])
		return -EINVAL;

	task = nb9_get_task(mb.pid);
	if (!task)
		return -ESRCH;
	mm = get_task_mm(task);
	if (!mm) {
		put_task_struct(task);
		return -ESRCH;
	}

	down_read(&mm->mmap_lock);
	n = nb9_collect_bases(mm, name, bases, NB9_MAX_BASES);
	up_read(&mm->mmap_lock);

	if (n <= 0) {
		ret = -ENOENT;
	} else {
		int index = mb.index;

		if (index < 0)
			index = 0;
		if (index >= n) {
			ret = -ENOENT;
		} else {
			mb.base = bases[index];
			ret = 0;
		}
	}

	mmput(mm);
	put_task_struct(task);

	if (ret)
		return ret;
	if (copy_to_user((void __user *)arg, &mb, sizeof(mb)))
		return -EFAULT;
	return 0;
}

long nb9_mem_cmd(u32 cmd, unsigned long arg)
{
	struct nb9_copy_memory cm;

	if (cmd == OP_CMD_BASE)
		return nb9_module_base(arg);

	if (copy_from_user(&cm, (void __user *)arg, sizeof(cm)))
		return -EFAULT;
	if (!cm.pid || !cm.addr || !cm.buffer || !cm.size)
		return -EINVAL;

	return nb9_copy_mem(cm.pid, cm.addr, cm.buffer, cm.size,
			    cmd == OP_CMD_WRITE || cmd == OP_CMD_WRITE_SAFE);
}

/* ------------------------------------------------------------------ */
/* OP_CMD_GETPID: arg is a user pointer to the process name string.    */
/* ------------------------------------------------------------------ */
long nb9_getpid_cmd(unsigned long arg)
{
	struct task_struct *p;
	char name[256];
	int ret;

	if (!arg)
		return -EINVAL;

	ret = strncpy_from_user(name, (const char __user *)arg,
				sizeof(name) - 1);
	if (ret < 0)
		return -EFAULT;
	name[sizeof(name) - 1] = '\0';
	if (!name[0])
		return -EINVAL;

	rcu_read_lock();
	for_each_process(p) {
		char comm[TASK_COMM_LEN];
		size_t n;

		if (p->flags & PF_KTHREAD || !p->mm)
			continue;

		get_task_comm(comm, p);
		n = strlen(comm);
		if (n && !strncmp(name, comm, n)) {
			pid_t pid = task_tgid_nr(p);

			rcu_read_unlock();
			return pid;
		}
	}
	rcu_read_unlock();

	return -ESRCH;
}
