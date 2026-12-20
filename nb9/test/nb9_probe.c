// SPDX-License-Identifier: GPL-2.0
/*
 * NB9 user-space test client (static ARM64, run as root on the phone).
 *
 * It talks to the driver through ioctl(0, 601..630, arg), matching
 * kernel.h.  Tests are split so a panic can be attributed to one feature:
 *
 *   nb9_probe basic   read/write/base/getpid/touch/gyro/hide
 *   nb9_probe hwbp    data hardware breakpoint
 *   nb9_probe hook    execute breakpoint / capture
 *   nb9_probe brk     BRK command set (also execute breakpoint engine)
 *   nb9_probe all     everything in the order above
 */
#include <stdio.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>
#include <unistd.h>
#include <fcntl.h>
#include <dirent.h>
#include <sys/ioctl.h>
#include <sys/mman.h>

#define OP_CMD_READ                601
#define OP_CMD_WRITE               602
#define OP_CMD_BASE                603
#define OP_CMD_GETPID              604
#define OP_CMD_HIDE_PROCESS        605
#define OP_CMD_UN_HOOK             606
#define OP_CMD_RECOVER_PROCESS     607
#define OP_CMD_GYRO                608
#define OP_CMD_HWBP_ADD            609
#define OP_CMD_HWBP_GET_HITS       610
#define OP_CMD_HWBP_ENABLE         611
#define OP_CMD_HWBP_CLEAR          612
#define OP_CMD_HWBP_DISABLE        613
#define OP_CMD_UPDATE_TRACKING     614
#define OP_CMD_HOOK_ATTACH         615
#define OP_CMD_HOOK_DETACH         616
#define OP_CMD_HOOK_SET_ROT        617
#define OP_CMD_HOOK_STATUS         618
#define OP_CMD_HOOK_READREG        619
#define OP_CMD_READ_SAFE           620
#define OP_CMD_WRITE_SAFE          621
#define OP_CMD_BRK_ADD             622
#define OP_CMD_BRK_GET_HITS        623
#define OP_CMD_BRK_ENABLE          624
#define OP_CMD_BRK_CLEAR           625
#define OP_CMD_BRK_DISABLE         626
#define OP_CMD_BRK_UPDATE_TRACKING 627
#define OP_CMD_TOUCH_INIT          628
#define OP_CMD_TOUCH_EVENT         629
#define OP_CMD_TOUCH_DESTROY       630

struct nb9_copy_memory {
	int32_t pid;
	uint32_t pad;
	uint64_t addr;
	uint64_t buffer;
	uint64_t size;
};

struct nb9_module_base {
	int32_t pid;
	uint32_t pad;
	uint64_t name;
	uint64_t base;
	int16_t index;
	uint8_t pad2[6];
};

struct nb9_hook_status {
	uint8_t active;
	uint8_t armed;
	uint16_t pad;
	int32_t pid;
	uint64_t vaddr;
	uint64_t target_addr;
	uint32_t rot[3];
	uint32_t stack_rot[3];
	uint32_t stack_count;
	uint32_t stack_offset;
	uint64_t hit_count;
	uint64_t captured_x0;
};

struct nb9_hook_attach {
	int32_t pid;
	uint32_t pad;
	uint64_t target_addr;
};

struct nb9_hook_set_rot {
	uint32_t rot[3];
	uint32_t stack_rot[12];
	uint32_t stack_count;
	uint32_t stack_offset;
};

struct nb9_hook_read_reg {
	uint32_t reg_idx;
	uint32_t pad;
	uint64_t value;
	uint64_t hit_count;
};

struct nb9_hw_bp_info {
	int32_t pid;
	uint32_t pad;
	uint64_t addr;
	int32_t type;
	int32_t len;
	uint8_t is_write_gp_regs;
	int32_t gp_reg_count;
	int32_t gp_reg_indices[10];
	uint64_t gp_reg_values[10];
	uint8_t is_write_fp_regs;
	int32_t fp_reg_count;
	int32_t fp_reg_indices[10];
	uint64_t fp_reg_values[10][2];
};

struct nb9_regs_info {
	uint64_t regs[31];
	uint64_t sp;
	uint64_t pc;
	uint64_t pstate;
};

struct nb9_hit_item {
	int32_t task_id;
	uint32_t pad;
	uint64_t hit_addr;
	uint64_t hit_time;
	struct nb9_regs_info regs_info;
};

struct nb9_hit_args {
	int32_t pid;
	uint32_t pad;
	uint64_t addr;
	uint64_t out_buf;
	int32_t out_len;
	int32_t real_count;
};

struct nb9_gyro_cmd {
	int32_t enable;
	uint32_t type_mask;
	uint32_t x, y, z;
};

struct nb9_touch_init {
	int32_t max_x, max_y;
};

struct nb9_touch_event {
	uint32_t command;
	uint32_t x, y;
	uint16_t slot_mask;
	uint16_t reserved;
};

_Static_assert(sizeof(struct nb9_copy_memory) == 32, "abi");
_Static_assert(sizeof(struct nb9_module_base) == 32, "abi");
_Static_assert(sizeof(struct nb9_hw_bp_info) == 360, "abi");
_Static_assert(sizeof(struct nb9_hit_item) == 296, "abi");
_Static_assert(sizeof(struct nb9_hit_args) == 32, "abi");
_Static_assert(sizeof(struct nb9_hook_status) == 72, "abi");
_Static_assert(sizeof(struct nb9_hook_set_rot) == 68, "abi");
_Static_assert(sizeof(struct nb9_hook_read_reg) == 24, "abi");
_Static_assert(sizeof(struct nb9_gyro_cmd) == 20, "abi");
_Static_assert(sizeof(struct nb9_touch_event) == 16, "abi");

static int failures;

static int nb9_call(unsigned int cmd, void *arg)
{
	errno = 0;
	return ioctl(0, cmd, arg);
}

static void result(const char *name, int ok, const char *extra)
{
	printf("[%s] %s%s%s\n", ok ? " OK " : "FAIL", name,
	       extra && *extra ? ": " : "", extra ? extra : "");
	if (!ok)
		failures++;
}

static int test_probe(void)
{
	struct nb9_hook_status st;
	int r;

	memset(&st, 0, sizeof(st));
	r = nb9_call(OP_CMD_HOOK_STATUS, &st);
	printf("HOOK_STATUS ret=%d errno=%d active=%u armed=%u\n",
	       r, errno, st.active, st.armed);
	return r == 0;
}

static int test_getpid(void)
{
	char name[] = "nb9_probe";
	int r;

	r = nb9_call(OP_CMD_GETPID, name);
	printf("GETPID(%s) = %d (self=%d)\n", name, r, getpid());
	return r == getpid();
}

static int test_memory(void)
{
	uint64_t *page;
	uint64_t val;
	uint64_t newval = 0x1122334455667788ULL;
	struct nb9_copy_memory cm;
	int r;

	page = mmap(NULL, 4096, PROT_READ | PROT_WRITE,
		    MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	if (page == MAP_FAILED)
		return 0;
	*page = 0xaabbccdd00112233ULL;

	memset(&cm, 0, sizeof(cm));
	cm.pid = getpid();
	cm.addr = (uint64_t)(uintptr_t)page;
	cm.buffer = (uint64_t)(uintptr_t)&val;
	cm.size = sizeof(val);
	val = 0;
	r = nb9_call(OP_CMD_READ, &cm);
	printf("READ ret=%d val=0x%llx\n", r, (unsigned long long)val);
	if (r || val != *page)
		return 0;

	memset(&cm, 0, sizeof(cm));
	cm.pid = getpid();
	cm.addr = (uint64_t)(uintptr_t)page;
	cm.buffer = (uint64_t)(uintptr_t)&newval;
	cm.size = sizeof(newval);
	r = nb9_call(OP_CMD_WRITE, &cm);
	printf("WRITE ret=%d mem=0x%llx\n", r, (unsigned long long)*page);
	return r == 0 && *page == newval;
}

static int test_base(void)
{
	struct nb9_module_base mb;
	int r;
	char extra[128];

	memset(&mb, 0, sizeof(mb));
	mb.pid = getpid();
	mb.name = (uint64_t)(uintptr_t)"nb9_probe";
	r = nb9_call(OP_CMD_BASE, &mb);
	snprintf(extra, sizeof(extra), "ret=%d base=0x%llx", r,
		 (unsigned long long)mb.base);
	result("BASE nb9_probe", r == 0 && mb.base != 0, extra);
	return r == 0 && mb.base != 0;
}

static int test_touch(void)
{
	struct nb9_touch_init ti = { 1080, 2400 };
	struct nb9_touch_event ev;
	int r;

	r = nb9_call(OP_CMD_TOUCH_INIT, &ti);
	printf("TOUCH_INIT ret=%d errno=%d\n", r, errno);
	if (r)
		return 0;

	memset(&ev, 0, sizeof(ev));
	ev.command = 1; /* DOWN */
	ev.x = 500;
	ev.y = 1000;
	ev.slot_mask = 1;
	r = nb9_call(OP_CMD_TOUCH_EVENT, &ev);
	printf("TOUCH_DOWN ret=%d errno=%d\n", r, errno);
	if (r)
		return 0;

	usleep(50000);
	ev.command = 2; /* MOVE */
	ev.x = 520;
	ev.y = 1020;
	r = nb9_call(OP_CMD_TOUCH_EVENT, &ev);
	printf("TOUCH_MOVE ret=%d errno=%d\n", r, errno);

	usleep(50000);
	ev.command = 3; /* UP */
	r = nb9_call(OP_CMD_TOUCH_EVENT, &ev);
	printf("TOUCH_UP ret=%d errno=%d\n", r, errno);

	r = nb9_call(OP_CMD_TOUCH_DESTROY, NULL);
	printf("TOUCH_DESTROY ret=%d errno=%d\n", r, errno);
	return 1;
}

static int test_gyro(void)
{
	struct nb9_gyro_cmd gc;
	int r;

	memset(&gc, 0, sizeof(gc));
	gc.enable = 1;
	gc.type_mask = 3;
	gc.x = 0x3f800000; /* 1.0f */
	gc.y = 0x3f800000;
	gc.z = 0x3f800000;
	r = nb9_call(OP_CMD_GYRO, &gc);
	printf("GYRO enable ret=%d errno=%d\n", r, errno);

	gc.enable = 0;
	r = nb9_call(OP_CMD_GYRO, &gc);
	printf("GYRO disable ret=%d errno=%d\n", r, errno);
	return 1;
}

static int test_hide(void)
{
	DIR *d;
	int r;
	int ok;

	r = nb9_call(OP_CMD_HIDE_PROCESS, NULL);
	printf("HIDE ret=%d errno=%d\n", r, errno);
	ok = (r == 0);

	/* Exercise next_tgid() while this pid is hidden. */
	d = opendir("/proc");
	if (d) {
		while (readdir(d))
			;
		closedir(d);
	}

	r = nb9_call(OP_CMD_RECOVER_PROCESS, NULL);
	printf("RECOVER ret=%d errno=%d\n", r, errno);
	return ok && r == 0;
}

static volatile uint64_t watched_var;

static int test_hwbp(void)
{
	struct nb9_hw_bp_info info;
	struct nb9_hit_args ha;
	struct nb9_hit_item hits[4];
	int r;

	memset(&info, 0, sizeof(info));
	info.pid = getpid();
	info.addr = (uint64_t)(uintptr_t)&watched_var;
	info.type = 2; /* W */
	info.len = 8;
	r = nb9_call(OP_CMD_HWBP_ADD, &info);
	printf("HWBP_ADD ret=%d errno=%d\n", r, errno);
	if (r)
		return 0;

	watched_var = 0xdeadbeefcafebabeULL;
	usleep(20000);

	memset(&ha, 0, sizeof(ha));
	ha.pid = getpid();
	ha.addr = (uint64_t)(uintptr_t)&watched_var;
	ha.out_buf = (uint64_t)(uintptr_t)hits;
	ha.out_len = 4;
	r = nb9_call(OP_CMD_HWBP_GET_HITS, &ha);
	printf("HWBP_GET_HITS ret=%d real_count=%d hit_addr=0x%llx pc=0x%llx\n",
	       r, ha.real_count,
	       ha.real_count > 0 ? (unsigned long long)hits[0].hit_addr : 0ULL,
	       ha.real_count > 0 ? (unsigned long long)hits[0].regs_info.pc : 0ULL);

	nb9_call(OP_CMD_HWBP_DISABLE, &info);
	nb9_call(OP_CMD_HWBP_CLEAR, NULL);
	return r == 0 && ha.real_count > 0;
}

__attribute__((noinline)) static int hook_target(int x)
{
	__asm__ __volatile__("" ::: "memory");
	return x + 1;
}

static int test_hook(void)
{
	struct nb9_hook_attach ha;
	struct nb9_hook_set_rot rot;
	struct nb9_hook_status st;
	struct nb9_hook_read_reg rr;
	int r;
	int val;

	memset(&ha, 0, sizeof(ha));
	ha.pid = getpid();
	ha.target_addr = (uint64_t)(uintptr_t)&hook_target;
	r = nb9_call(OP_CMD_HOOK_ATTACH, &ha);
	printf("HOOK_ATTACH ret=%d errno=%d target=0x%llx\n", r, errno,
	       (unsigned long long)ha.target_addr);
	if (r)
		return 0;

	memset(&rot, 0, sizeof(rot));
	rot.rot[2] = 2; /* capture */
	rot.stack_count = 0;
	r = nb9_call(OP_CMD_HOOK_SET_ROT, &rot);
	printf("HOOK_SET_ROT ret=%d errno=%d\n", r, errno);

	val = hook_target(0x12345678);
	printf("hook_target returned %d, sleeping\n", val);
	usleep(20000);

	memset(&st, 0, sizeof(st));
	r = nb9_call(OP_CMD_HOOK_STATUS, &st);
	printf("HOOK_STATUS ret=%d active=%u armed=%u hits=%llu x0=0x%llx\n",
	       r, st.active, st.armed, (unsigned long long)st.hit_count,
	       (unsigned long long)st.captured_x0);

	memset(&rr, 0, sizeof(rr));
	rr.reg_idx = 0;
	r = nb9_call(OP_CMD_HOOK_READREG, &rr);
	printf("HOOK_READREG x0 ret=%d value=0x%llx hits=%llu\n", r,
	       (unsigned long long)rr.value,
	       (unsigned long long)rr.hit_count);

	nb9_call(OP_CMD_HOOK_DETACH, NULL);
	return 1;
}

__attribute__((noinline)) static int brk_target(int x)
{
	__asm__ __volatile__("" ::: "memory");
	return x + 2;
}

static int test_brk(void)
{
	struct nb9_hw_bp_info info;
	struct nb9_hit_args ha;
	struct nb9_hit_item hits[4];
	int r;

	memset(&info, 0, sizeof(info));
	info.pid = getpid();
	info.addr = (uint64_t)(uintptr_t)&brk_target;
	info.type = 4; /* X */
	info.len = 4;
	r = nb9_call(OP_CMD_BRK_ADD, &info);
	printf("BRK_ADD ret=%d errno=%d addr=0x%llx\n", r, errno,
	       (unsigned long long)info.addr);
	if (r)
		return 0;

	brk_target(0x55);
	usleep(20000);

	memset(&ha, 0, sizeof(ha));
	ha.pid = getpid();
	ha.addr = (uint64_t)(uintptr_t)&brk_target;
	ha.out_buf = (uint64_t)(uintptr_t)hits;
	ha.out_len = 4;
	r = nb9_call(OP_CMD_BRK_GET_HITS, &ha);
	printf("BRK_GET_HITS ret=%d real_count=%d x0=0x%llx\n", r,
	       ha.real_count,
	       ha.real_count > 0 ? (unsigned long long)hits[0].regs_info.regs[0] : 0ULL);

	nb9_call(OP_CMD_BRK_DISABLE, &info);
	nb9_call(OP_CMD_BRK_CLEAR, NULL);
	return r == 0 && ha.real_count > 0;
}


static int test_unhook(void)
{
	struct nb9_hook_status st;
	int r, r2;

	r = nb9_call(OP_CMD_UN_HOOK, NULL);
	printf("UNHOOK ret=%d errno=%d\n", r, errno);

	memset(&st, 0, sizeof(st));
	r2 = nb9_call(OP_CMD_HOOK_STATUS, &st);
	printf("AFTER_UNHOOK HOOK_STATUS ret=%d errno=%d\n", r2, errno);

	return r == 0 && r2 != 0;
}


__attribute__((noinline)) static uint64_t mode4_target(uint64_t a, uint64_t b,
						       uint64_t c, uint64_t d,
						       uint64_t e, uint64_t f)
{
	__asm__ __volatile__("" ::: "memory");
	return d ^ e ^ f ^ (a & 0) ^ (b & 0) ^ (c & 0);
}

static int test_hook_f3(void)
{
	struct nb9_hook_attach ha;
	struct nb9_hook_set_rot rot;
	struct nb9_hook_status st;
	uint64_t got, want;
	int r;

	memset(&ha, 0, sizeof(ha));
	ha.pid = getpid();
	ha.target_addr = (uint64_t)(uintptr_t)&mode4_target;
	r = nb9_call(OP_CMD_HOOK_ATTACH, &ha);
	printf("HOOKF3_ATTACH ret=%d errno=%d target=0x%llx\n", r, errno,
	       (unsigned long long)ha.target_addr);
	if (r)
		return 0;

	want = 0x3f800000ULL ^ 0x40000000ULL ^ 0x40400000ULL;
	memset(&rot, 0, sizeof(rot));
	rot.rot[2] = 4;
	rot.stack_rot[0] = 3;
	rot.stack_rot[1] = 0x3f800000;
	rot.stack_rot[2] = 1;
	rot.stack_rot[3] = 4;
	rot.stack_rot[4] = 0x40000000;
	rot.stack_rot[5] = 1;
	rot.stack_rot[6] = 5;
	rot.stack_rot[7] = 0x40400000;
	rot.stack_rot[8] = 1;
	rot.stack_count = 9;
	r = nb9_call(OP_CMD_HOOK_SET_ROT, &rot);
	printf("HOOKF3_SET_ROT ret=%d errno=%d\n", r, errno);

	got = mode4_target(1, 2, 3, 0, 0, 0);
	printf("mode4_target returned 0x%llx want 0x%llx\n",
	       (unsigned long long)got, (unsigned long long)want);

	memset(&st, 0, sizeof(st));
	nb9_call(OP_CMD_HOOK_STATUS, &st);
	printf("HOOKF3_STATUS hits=%llu\n",
	       (unsigned long long)st.hit_count);

	nb9_call(OP_CMD_HOOK_DETACH, NULL);
	return got == want && st.hit_count > 0;
}


__attribute__((noinline)) static float fp_target(float a)
{
	__asm__ __volatile__("" ::: "memory");
	return a * 2.0f;
}

static int test_hwbp_fp(void)
{
	struct nb9_hw_bp_info info;
	float got;
	int r;

	memset(&info, 0, sizeof(info));
	info.pid = getpid();
	info.addr = (uint64_t)(uintptr_t)&fp_target;
	info.type = 4; /* X */
	info.len = 4;
	info.is_write_fp_regs = 1;
	info.fp_reg_count = 1;
	info.fp_reg_indices[0] = 0;
	info.fp_reg_values[0][0] = 0x3fc00000; /* 1.5f */
	info.fp_reg_values[0][1] = 0;

	r = nb9_call(OP_CMD_HWBP_ADD, &info);
	printf("HWBP_FP_ADD ret=%d errno=%d\n", r, errno);
	if (r)
		return 0;

	got = fp_target(0.25f);
	printf("fp_target(0.25) = %f bits=0x%08x (want 3.0f)\n", got,
	       *(uint32_t *)&got);

	nb9_call(OP_CMD_HWBP_DISABLE, &info);
	nb9_call(OP_CMD_HWBP_CLEAR, NULL);
	return *(uint32_t *)&got == 0x40400000;
}

int main(int argc, char **argv)
{
	const char *which = argc > 1 ? argv[1] : "basic";
	int do_basic = !strcmp(which, "all") || !strcmp(which, "basic");
	int do_hwbp = !strcmp(which, "all") || !strcmp(which, "hwbp");
	int do_hook = !strcmp(which, "all") || !strcmp(which, "hook");
	int do_brk = !strcmp(which, "all") || !strcmp(which, "brk");
	int do_unhook = !strcmp(which, "unhook");
	int do_hookf3 = !strcmp(which, "hookf3");
	int do_fpreg = !strcmp(which, "fpreg");

	setvbuf(stdout, NULL, _IONBF, 0);
	printf("nb9_probe pid=%d mode=%s\n", getpid(), which);

	if (do_basic) {
		result("PROBE", test_probe(), NULL);
		result("GETPID", test_getpid(), NULL);
		result("MEMORY", test_memory(), NULL);
		result("BASE", test_base(), NULL);
		result("TOUCH", test_touch(), NULL);
		result("GYRO", test_gyro(), NULL);
		result("HIDE", test_hide(), NULL);
	}
	if (do_hwbp)
		result("HWBP", test_hwbp(), NULL);
	if (do_hook)
		result("HOOK", test_hook(), NULL);
	if (do_brk)
		result("BRK", test_brk(), NULL);
	if (do_hookf3)
		result("HOOKF3", test_hook_f3(), NULL);
	if (do_fpreg)
		result("HWBP_FP", test_hwbp_fp(), NULL);
	if (do_unhook)
		result("UNHOOK", test_unhook(), NULL);

	printf("DONE failures=%d\n", failures);
	return failures ? 1 : 0;
}
