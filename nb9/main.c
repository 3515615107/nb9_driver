// SPDX-License-Identifier: GPL-2.0
/*
 * NB9 kernel driver - core.
 *
 * Every ioctl(2) enters the kernel through __arm64_sys_ioctl().  That
 * function is CFI protected through a jump table on this kernel, so
 * rewriting sys_call_table[] is not an option: el0_svc_common() validates
 * that the target is inside the syscall-style CFI jump table.  Instead we
 * put a kprobe on __arm64_sys_ioctl() and, for commands 601..630, redirect
 * execution to our own function.  The redirection happens at the syscall
 * wrapper entry with the real kernel registers, so our function runs in
 * ordinary, sleepable syscall context and returns straight to
 * el0_svc_common().  A module reference is taken before the redirect so
 * rmmod cannot race with an in-flight command.
 */
#include <linux/module.h>
#include <linux/kernel.h>
#include <linux/init.h>
#include <linux/kprobes.h>
#include <linux/sched.h>
#include <linux/slab.h>
#include <linux/uaccess.h>
#include <linux/pid.h>
#include <linux/pid_namespace.h>
#include <linux/moduleloader.h>
#include <asm/ptrace.h>
#include <asm/unistd.h>

#include "nb9.h"

typedef long (*nb9_syscall_fn_t)(const struct pt_regs *regs);

static unsigned long (*nb9_klookup_fn)(const char *name);
static nb9_syscall_fn_t nb9_orig_ioctl;
static bool nb9_ioctl_probed;

static bool nb9_disable_ioctl;
static bool nb9_disable_hw;
static bool nb9_disable_gyro;
static bool nb9_disable_hide;
static bool nb9_disable_touch;
static bool nb9_safe;
static bool nb9_debug;

module_param_named(safe, nb9_safe, bool, 0644);
module_param_named(debug, nb9_debug, bool, 0644);
module_param_named(disable_ioctl, nb9_disable_ioctl, bool, 0644);
module_param_named(disable_hw, nb9_disable_hw, bool, 0644);
module_param_named(disable_gyro, nb9_disable_gyro, bool, 0644);
module_param_named(disable_hide, nb9_disable_hide, bool, 0644);
module_param_named(disable_touch, nb9_disable_touch, bool, 0644);
MODULE_PARM_DESC(safe, "only resolve kallsyms and return");
MODULE_PARM_DESC(debug, "log every NB9 command");
MODULE_PARM_DESC(disable_ioctl, "do not install the ioctl kprobe");
MODULE_PARM_DESC(disable_hw, "do not init hwbp/hook subsystem");
MODULE_PARM_DESC(disable_gyro, "do not init gyro hooks");
MODULE_PARM_DESC(disable_hide, "do not init /proc hide kretprobe");
MODULE_PARM_DESC(disable_touch, "do not init touch subsystem");

/*
 * kallsyms_lookup_name is called through a runtime-resolved pointer.  The
 * kernel CFI sanitizer would otherwise emit an icall check for it; keep the
 * call unchecked so a toolchain/type-hash mismatch can never panic the
 * device during module init.
 */
__nocfi unsigned long nb9_kallsyms(const char *name)
{
	if (!nb9_klookup_fn)
		return 0;
	return nb9_klookup_fn(name);
}

struct task_struct *nb9_get_task(pid_t pid)
{
	struct pid *p;
	struct task_struct *task;

	if (pid <= 0)
		return NULL;

	p = find_get_pid(pid);
	if (!p)
		return NULL;
	task = get_pid_task(p, PIDTYPE_PID);
	put_pid(p);
	return task;
}

/* ------------------------------------------------------------------ */
/* Resolve kallsyms_lookup_name without it being exported.             */
/* ------------------------------------------------------------------ */
static int nb9_resolve_kallsyms(void)
{
	struct kprobe kp;
	int ret;

	memset(&kp, 0, sizeof(kp));
	kp.symbol_name = "kallsyms_lookup_name";

	ret = register_kprobe(&kp);
	if (ret) {
		pr_err("nb9: register_kprobe(kallsyms_lookup_name) failed: %d\n",
		       ret);
		return ret;
	}

	nb9_klookup_fn = (unsigned long (*)(const char *))kp.addr;
	unregister_kprobe(&kp);

	if (!nb9_klookup_fn)
		return -EINVAL;
	return 0;
}

/* ------------------------------------------------------------------ */
/* ioctl redirection                                                   */
/* ------------------------------------------------------------------ */
static __nocfi long nb9_sys_ioctl_entry(const struct pt_regs *uregs)
{
	u32 cmd;
	unsigned long arg;
	long ret;

	if (!uregs)
		return -EFAULT;

	cmd = (u32)uregs->regs[1];
	arg = uregs->regs[2];

	if (READ_ONCE(nb9_debug))
		pr_info("nb9: entry cmd=%u arg=%lx\n", cmd, arg);

	if (cmd >= NB9_CMD_MIN && cmd <= NB9_CMD_MAX)
		ret = nb9_handle_cmd(cmd, arg);
	else
		ret = nb9_orig_ioctl(uregs);
	/*
	 * Balance the reference taken in nb9_ioctl_pre() before the
	 * redirect.  Safe: this is plain syscall context.
	 */
	if (cmd >= NB9_CMD_MIN && cmd <= NB9_CMD_MAX)
		module_put(THIS_MODULE);

	return ret;
}

static int nb9_ioctl_pre(struct kprobe *p, struct pt_regs *regs)
{
	struct pt_regs *uregs;
	u32 cmd;

	/*
	 * __arm64_sys_ioctl(const struct pt_regs *regs) is entered with x0
	 * pointing at the EL0 register frame.
	 */
	uregs = (struct pt_regs *)regs->regs[0];
	if (!uregs)
		return 0;

	cmd = (u32)uregs->regs[1];
	if (cmd < NB9_CMD_MIN || cmd > NB9_CMD_MAX)
		return 0;

	if (!try_module_get(THIS_MODULE))
		return 0;

	if (READ_ONCE(nb9_debug))
		pr_info("nb9: redirect cmd=%u\n", cmd);

	/* Resume at our handler instead of the original syscall wrapper. */
	instruction_pointer_set(regs, (unsigned long)nb9_sys_ioctl_entry);
	return 1;
}

static struct kprobe nb9_ioctl_kp = {
	.symbol_name = "__arm64_sys_ioctl",
	.pre_handler = nb9_ioctl_pre,
};

static int nb9_install_ioctl_hook(void)
{
	int ret;

	ret = register_kprobe(&nb9_ioctl_kp);
	if (ret) {
		pr_err("nb9: __arm64_sys_ioctl kprobe failed: %d\n", ret);
		return ret;
	}

	nb9_orig_ioctl = (nb9_syscall_fn_t)nb9_ioctl_kp.addr;
	if (!nb9_orig_ioctl) {
		unregister_kprobe(&nb9_ioctl_kp);
		return -ENOENT;
	}

	nb9_ioctl_probed = true;
	pr_info("nb9: ioctl hook installed\n");
	return 0;
}

static void nb9_remove_ioctl_hook(void)
{
	if (!nb9_ioctl_probed)
		return;
	unregister_kprobe(&nb9_ioctl_kp);
	nb9_ioctl_probed = false;
	nb9_orig_ioctl = NULL;
}

/* ------------------------------------------------------------------ */
/* command dispatcher                                                  */
/* ------------------------------------------------------------------ */
int nb9_handle_cmd(u32 cmd, unsigned long arg)
{
	switch (cmd) {
	case OP_CMD_READ:
	case OP_CMD_WRITE:
	case OP_CMD_BASE:
	case OP_CMD_READ_SAFE:
	case OP_CMD_WRITE_SAFE:
		return (int)nb9_mem_cmd(cmd, arg);

	case OP_CMD_GETPID:
		return (int)nb9_getpid_cmd(arg);

	case OP_CMD_HIDE_PROCESS:
	case OP_CMD_RECOVER_PROCESS:
		return (int)nb9_hide_cmd(cmd);

	case OP_CMD_UN_HOOK:
		nb9_unhook_all();
		return 0;

	case OP_CMD_GYRO:
		return (int)nb9_gyro_cmd(arg);

	case OP_CMD_HWBP_ADD:
	case OP_CMD_HWBP_GET_HITS:
	case OP_CMD_HWBP_ENABLE:
	case OP_CMD_HWBP_CLEAR:
	case OP_CMD_HWBP_DISABLE:
	case OP_CMD_UPDATE_TRACKING:
	case OP_CMD_HOOK_ATTACH:
	case OP_CMD_HOOK_DETACH:
	case OP_CMD_HOOK_SET_ROT:
	case OP_CMD_HOOK_STATUS:
	case OP_CMD_HOOK_READREG:
	case OP_CMD_BRK_ADD:
	case OP_CMD_BRK_GET_HITS:
	case OP_CMD_BRK_ENABLE:
	case OP_CMD_BRK_CLEAR:
	case OP_CMD_BRK_DISABLE:
	case OP_CMD_BRK_UPDATE_TRACKING:
		return (int)nb9_hw_cmd(cmd, arg);

	case OP_CMD_TOUCH_INIT:
	case OP_CMD_TOUCH_EVENT:
	case OP_CMD_TOUCH_DESTROY:
		return (int)nb9_touch_cmd(cmd, arg);

	default:
		return -ENOTTY;
	}
}

/* Called from the ioctl handler: tear every hook down, keep module loaded. */
void nb9_unhook_all(void)
{
	nb9_remove_ioctl_hook();
	nb9_hw_exit();
	nb9_gyro_exit();
	nb9_hide_exit();
	nb9_touch_exit();
}

/* ------------------------------------------------------------------ */
/* module init / exit                                                  */
/* ------------------------------------------------------------------ */
static int __init nb9_init(void)
{
	int ret;

	pr_info("nb9: loading (safe=%d ioctl=%d hw=%d gyro=%d hide=%d touch=%d)\n",
		nb9_safe, !nb9_disable_ioctl, !nb9_disable_hw,
		!nb9_disable_gyro, !nb9_disable_hide, !nb9_disable_touch);

	/* ABI sanity checks against kernel.h's static_asserts. */
	BUILD_BUG_ON(sizeof(struct nb9_copy_memory) != 32);
	BUILD_BUG_ON(sizeof(struct nb9_module_base) != 32);
	BUILD_BUG_ON(sizeof(struct nb9_tracking_data) != 32);
	BUILD_BUG_ON(sizeof(struct nb9_hw_bp_info) != 360);
	BUILD_BUG_ON(sizeof(struct nb9_hit_item) != 296);
	BUILD_BUG_ON(sizeof(struct nb9_hit_args) != 32);
	BUILD_BUG_ON(sizeof(struct nb9_regs_info) != 272);
	BUILD_BUG_ON(sizeof(struct nb9_hook_attach) != 16);
	BUILD_BUG_ON(sizeof(struct nb9_hook_set_rot) != 68);
	BUILD_BUG_ON(sizeof(struct nb9_hook_status) != 72);
	BUILD_BUG_ON(sizeof(struct nb9_hook_read_reg) != 24);
	BUILD_BUG_ON(sizeof(struct nb9_gyro_cmd) != 20);
	BUILD_BUG_ON(sizeof(struct nb9_touch_init) != 8);
	BUILD_BUG_ON(sizeof(struct nb9_touch_event) != 16);

	pr_info("nb9: stage 1: resolve kallsyms_lookup_name\n");
	ret = nb9_resolve_kallsyms();
	if (ret) {
		pr_err("nb9: cannot resolve kallsyms_lookup_name: %d\n", ret);
		return ret;
	}
	pr_info("nb9: kallsyms_lookup_name = %px\n", (void *)nb9_klookup_fn);

	if (nb9_safe) {
		pr_info("nb9: safe mode, no hooks installed\n");
		return 0;
	}

	if (!nb9_disable_hw) {
		pr_info("nb9: stage 2: hwbp/hook init\n");
		nb9_hw_init();
		pr_info("nb9: hwbp/hook init done\n");
	}
	if (!nb9_disable_gyro) {
		pr_info("nb9: stage 3: gyro init\n");
		nb9_gyro_init();
		pr_info("nb9: gyro init done\n");
	}
	if (!nb9_disable_hide) {
		pr_info("nb9: stage 4: hide init\n");
		nb9_hide_init();
		pr_info("nb9: hide init done\n");
	}
	if (!nb9_disable_touch) {
		pr_info("nb9: stage 5: touch init\n");
		nb9_touch_init();
		pr_info("nb9: touch init done\n");
	}

	if (nb9_disable_ioctl) {
		pr_info("nb9: ioctl hook disabled, module idle\n");
		return 0;
	}

	pr_info("nb9: stage 6: ioctl hook init\n");
	ret = nb9_install_ioctl_hook();
	if (ret) {
		pr_err("nb9: cannot install ioctl hook: %d\n", ret);
		nb9_hw_exit();
		nb9_gyro_exit();
		nb9_hide_exit();
		nb9_touch_exit();
		return ret;
	}

	pr_info("nb9: loaded\n");
	return 0;
}

static void __exit nb9_exit(void)
{
	pr_info("nb9: unloading\n");
	nb9_unhook_all();
	pr_info("nb9: unloaded\n");
}

module_init(nb9_init);
module_exit(nb9_exit);

MODULE_LICENSE("GPL");
MODULE_DESCRIPTION("NB9 kernel driver");
MODULE_AUTHOR("NB9");
