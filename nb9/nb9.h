/* SPDX-License-Identifier: GPL-2.0 */
/*
 * NB9 kernel driver - ABI shared with the userspace client (kernel.h).
 *
 * The userspace side talks to us through ioctl(0, cmd, arg); the driver
 * replaces sys_call_table[__NR_ioctl] and dispatches commands 601..630.
 */
#ifndef _NB9_H
#define _NB9_H

#include <linux/types.h>
#include <linux/sched.h>
#include <linux/sched/signal.h>
#include <linux/sched/task.h>
#include <linux/pid.h>
#include <linux/mm.h>
#include <linux/uaccess.h>
#include <linux/ktime.h>
#include <linux/list.h>
#include <linux/spinlock.h>
#include <linux/mutex.h>

/* ------------------------------------------------------------------ */
/* ioctl commands                                                      */
/* ------------------------------------------------------------------ */
#define OP_CMD_READ                 601
#define OP_CMD_WRITE                602
#define OP_CMD_BASE                 603
#define OP_CMD_GETPID               604
#define OP_CMD_HIDE_PROCESS         605
#define OP_CMD_UN_HOOK              606
#define OP_CMD_RECOVER_PROCESS      607
#define OP_CMD_GYRO                 608
#define OP_CMD_HWBP_ADD             609
#define OP_CMD_HWBP_GET_HITS        610
#define OP_CMD_HWBP_ENABLE          611
#define OP_CMD_HWBP_CLEAR           612
#define OP_CMD_HWBP_DISABLE         613
#define OP_CMD_UPDATE_TRACKING      614
#define OP_CMD_HOOK_ATTACH          615
#define OP_CMD_HOOK_DETACH          616
#define OP_CMD_HOOK_SET_ROT         617
#define OP_CMD_HOOK_STATUS          618
#define OP_CMD_HOOK_READREG         619
#define OP_CMD_READ_SAFE            620
#define OP_CMD_WRITE_SAFE           621
#define OP_CMD_BRK_ADD              622
#define OP_CMD_BRK_GET_HITS         623
#define OP_CMD_BRK_ENABLE           624
#define OP_CMD_BRK_CLEAR            625
#define OP_CMD_BRK_DISABLE          626
#define OP_CMD_BRK_UPDATE_TRACKING  627
#define OP_CMD_TOUCH_INIT           628
#define OP_CMD_TOUCH_EVENT          629
#define OP_CMD_TOUCH_DESTROY        630

#define NB9_CMD_MIN                 OP_CMD_READ
#define NB9_CMD_MAX                 OP_CMD_TOUCH_DESTROY

#define MAX_MODIFY_REGS     10
#define BRK_MAX_HIT_RECORDS 16
#define STACK_ROT_MAX       12

#define HW_BP_TYPE_R    1
#define HW_BP_TYPE_W    2
#define HW_BP_TYPE_RW   3
#define HW_BP_TYPE_X    4
#define BRK_BP_TYPE_X   4

#define GYRO_MASK_GYRO  (1u << 0)
#define GYRO_MASK_UNCAL (1u << 1)
#define GYRO_MASK_ALL   (GYRO_MASK_GYRO | GYRO_MASK_UNCAL)

#define NB9_TOUCH_SLOTS 10
#define NB9_TOUCH_MASK  ((1U << NB9_TOUCH_SLOTS) - 1U)

/* ------------------------------------------------------------------ */
/* ABI structures (must match kernel.h byte for byte)                  */
/* ------------------------------------------------------------------ */
struct nb9_tracking_data {
	u8  is_active;
	u64 bp_addr;
	u32 x;
	u32 y;
	u32 z;
};

struct nb9_hw_bp_info {
	s32 pid;
	u32 pad;
	u64 addr;
	s32 type;
	s32 len;

	u8  is_write_gp_regs;
	s32 gp_reg_count;
	s32 gp_reg_indices[MAX_MODIFY_REGS];
	u64 gp_reg_values[MAX_MODIFY_REGS];

	u8  is_write_fp_regs;
	s32 fp_reg_count;
	s32 fp_reg_indices[MAX_MODIFY_REGS];
	u64 fp_reg_values[MAX_MODIFY_REGS][2];
};

struct nb9_regs_info {
	u64 regs[31];
	u64 sp;
	u64 pc;
	u64 pstate;
};

struct nb9_hit_item {
	s32 task_id;
	u32 pad;
	u64 hit_addr;
	u64 hit_time;
	struct nb9_regs_info regs_info;
};

struct nb9_hit_args {
	s32 pid;
	u32 pad;
	u64 addr;
	u64 out_buf;
	s32 out_len;
	s32 real_count;
};

struct nb9_copy_memory {
	s32 pid;
	u32 pad;
	u64 addr;
	u64 buffer;
	u64 size;
};

struct nb9_module_base {
	s32 pid;
	u32 pad;
	u64 name;
	u64 base;
	s16 index;
	u8  pad2[6];
};

struct nb9_hook_attach {
	s32 pid;
	u32 pad;
	u64 target_addr;
};

struct nb9_hook_set_rot {
	u32 rot[3];
	u32 stack_rot[STACK_ROT_MAX];
	u32 stack_count;
	u32 stack_offset;
};

struct nb9_hook_status {
	u8  active;
	u8  armed;
	u16 pad;
	s32 pid;
	u64 vaddr;
	u64 target_addr;
	u32 rot[3];
	u32 stack_rot[3];
	u32 stack_count;
	u32 stack_offset;
	u64 hit_count;
	u64 captured_x0;
};

struct nb9_hook_read_reg {
	u32 reg_idx;
	u32 pad;
	u64 value;
	u64 hit_count;
};

struct nb9_gyro_cmd {
	s32 enable;
	u32 type_mask;
	u32 x;
	u32 y;
	u32 z;
};

struct nb9_touch_init {
	s32 max_x;
	s32 max_y;
};

struct nb9_touch_event {
	u32 command;
	u32 x;
	u32 y;
	u16 slot_mask;
	u16 reserved;
};

enum nb9_touch_command {
	NB9_TOUCH_DOWN = 1,
	NB9_TOUCH_MOVE = 2,
	NB9_TOUCH_UP   = 3,
};

/* ------------------------------------------------------------------ */
/* core helpers                                                        */
/* ------------------------------------------------------------------ */
unsigned long nb9_kallsyms(const char *name);
struct task_struct *nb9_get_task(pid_t pid);

int nb9_handle_cmd(u32 cmd, unsigned long arg);
void nb9_unhook_all(void);

/* memory / process commands */
long nb9_mem_cmd(u32 cmd, unsigned long arg);
long nb9_getpid_cmd(unsigned long arg);

/* subsystem commands */
long nb9_hw_cmd(u32 cmd, unsigned long arg);
long nb9_hide_cmd(u32 cmd);
long nb9_gyro_cmd(unsigned long arg);
long nb9_touch_cmd(u32 cmd, unsigned long arg);

/* subsystem lifecycle */
int  nb9_hw_init(void);
void nb9_hw_exit(void);
int  nb9_hide_init(void);
void nb9_hide_exit(void);
int  nb9_gyro_init(void);
void nb9_gyro_exit(void);
int  nb9_touch_init(void);
void nb9_touch_exit(void);

#endif /* _NB9_H */
