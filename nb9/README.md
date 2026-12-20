# NB9 内核模块

按当前目录 `kernel.h` 的 ABI（命令 601–630）实现的内核模块，使用
`~/android_kernel_oneplus_sm8250`（已构建的 `out/` 树）编译。

- 源码：`/root/驱动/nb9/`
- 生成物：`/root/驱动/nb9_driver.ko`（`nb9/nb9_driver.ko` 的副本）
- vermagic：`4.19.325-cip137-st21-perf-g9a15643e7397 SMP preempt mod_unload modversions aarch64`

## 编译

```sh
cd /root/驱动/nb9
export PATH="$HOME/clang-r596125/bin:$PATH"
make            # 内部调用 android_kernel_oneplus_sm8250/out 外部模块构建
```

或直接运行：

```sh
/root/驱动/build.sh
```

## 加载

```sh
adb push nb9_driver.ko /data/local/tmp/
adb shell su -c 'insmod /data/local/tmp/nb9_driver.ko'
adb shell su -c 'dmesg | tail'
```

卸载：

```sh
adb shell su -c 'rmmod nb9_driver'
```

模块无签名（内核 `CONFIG_MODULE_SIG` 未开启），但需要 root 和允许模块加载的
SELinux 环境。

## ioctl 入口

`kernel.h` 的客户端直接对 fd 0 发 `ioctl(0, cmd, arg)`。本模块在
`__arm64_sys_ioctl` 上挂 kprobe：如果是 601–630 命令，就把 PC 重定向到模块
内的处理函数，在正常、可睡眠的系统调用上下文里执行；其他 ioctl 原样放行。
这样绕开了该内核 `sys_call_table` 的 CFI jump-table 范围校验。

## 命令实现

| 命令 | 实现 |
| --- | --- |
| 601/602/620/621 READ/WRITE | `access_process_vm()`，写操作带 `FOLL_FORCE`，单次上限 16MB |
| 603 BASE | 遍历目标任务 `mm->mmap`，按文件 dentry 名匹配，`index` 选择去重排序后的第 N 个基址 |
| 604 GETPID | 按 `comm` 前缀匹配进程名，返回 tgid |
| 605/606 HIDE/RECOVER | kretprobe `next_tgid`，把被隐藏 tgid 从 `/proc` readdir 结果中跳过 |
| 607 UNHOOK | 注销 ioctl kprobe、所有子系统的 kprobe/kretprobe、perf 事件和虚拟触摸设备 |
| 608 GYRO | kprobe `iio_push_to_buffers` 和 `input_event`，用 Q16.16 定点数缩放陀螺仪 X/Y/Z |
| 609–613 HWBP | perf 硬件断点（R/W/RW/X），支持命中寄存器改写、16 条命中环形记录、使能/禁用/清空 |
| 614 TRACKING | 按断点地址保存 x/y/z 跟踪数据 |
| 615–619 HOOK | 用 perf 执行断点实现 PTE hook 的命令语义：模式 2 捕获寄存器，模式 4 按 `stack_rot` 三元组改写 GP/FP 寄存器，模式 3 仅捕获 |
| 622–627 BRK | 复用执行断点引擎（不实际写入 BRK 指令），提供同样的命中记录和寄存器改写 |
| 628–630 TOUCH | 优先使用真实触摸屏，否则注册 `nb9_touch` 虚拟 input 设备；最多 10 个 slot，支持 DOWN/MOVE/UP |

### 热路径说明

- `perf_event_output_forward` 的 kprobe 用 `perf_event_output_forward.cfi_jt`
  作为 overflow handler，这样 arm64 的 breakpoint handler 才会按默认处理器
  进行单步，执行断点不会原地反复触发。
- 命中处理只用 spinlock/`trylock`，不在异常上下文睡眠。
- 断点寄存器改写通过 perf 的 `pt_regs` 和 FPSIMD save/load 完成。

## 已知限制

1. **PTE hook 是命令语义模拟**：没有真正改写目标进程代码页，也没有实现
   `PteKernelCopy`（模式 3）的数据搬运；模式 2（捕获）和模式 4（寄存器浮点
   三元组写入）可用。
2. **硬件断点受 CPU 调试寄存器数量限制**（通常执行断点 4 个、数据断点 4 个），
   hook、BRK、HWBP 共用这些槽位。
3. **陀螺仪**：该 OnePlus sm8250 内核的传感器数据主要走 SSC/ADSP（`sensors_ssc`
   只负责固件加载），内核里没有 IIO/input 陀螺仪数据路径，因此 608 命令在该
   设备上可能不产生实际效果；具体取决于目标机型的传感器驱动。
4. **hide_process 只过滤 `/proc` readdir**（`ps`/`pidof`），不隐藏直接
   `/proc/<pid>` 访问。
5. 所有功能仅用于自己的设备/调试环境。

## Panic 调试 / 分阶段加载

模块加载后如果不执行任何 NB9 命令，默认不会再注册 perf、hide、gyro 的
kprobe（它们改成首次使用时才注册），加载阶段只剩 ioctl kprobe。可以这样
逐段定位：

```sh
# 先抓上一次 panic（重启后）
su -c 'ls -la /sys/fs/pstore/'
su -c 'cat /sys/fs/pstore/console-ramoops* 2>/dev/null'
su -c 'cat /sys/fs/pstore/dmesg-ramoops* 2>/dev/null'
su -c 'cat /proc/last_kmsg 2>/dev/null'
su -c 'dmesg | grep -iE "nb9|CFI|panic|Oops|BUG"'

# 0. 只解析 kallsyms（测试 CFI 间接调用/模块是否能安全加载）
su -c 'insmod /data/local/tmp/nb9_driver.ko safe=1'
su -c 'dmesg | tail -30'
su -c 'rmmod nb9_driver'

# 1. 不装 ioctl hook，其余子系统只初始化状态（默认不注册 hook）
su -c 'insmod /data/local/tmp/nb9_driver.ko disable_ioctl=1 debug=1'
su -c 'dmesg | tail -30'
su -c 'rmmod nb9_driver'

# 2. 只装 ioctl hook，关掉其他子系统
su -c 'insmod /data/local/tmp/nb9_driver.ko disable_hw=1 disable_gyro=1 disable_hide=1 disable_touch=1 debug=1'
# 此时 Probe / HOOK_STATUS 应返回 0：
su -c 'python3 /data/local/tmp/test_probe.py'
su -c 'dmesg | tail -40'
su -c 'rmmod nb9_driver'
```

如果 `safe=1` 就 panic，看 pstore 里最后一条 `nb9:` 日志；如果日志里有
`CFI failure`，说明是 CFI 类型哈希问题，把 pstore 内容发出来。

### 最小 ioctl 探针

`test_probe.py` 只发 `OP_CMD_HOOK_STATUS (618)`，用来验证重定向入口不依赖
你的客户端：

```sh
su -c 'python3 /root/驱动/nb9/test_probe.py'
```

### 模块参数

| 参数 | 作用 |
| --- | --- |
| `safe=1` | 只解析 kallsyms 并返回，不装任何 hook |
| `debug=1` | 每条 601–630 命令打印 `nb9: entry/redirect` |
| `disable_ioctl=1` | 不安装 `__arm64_sys_ioctl` kprobe |
| `disable_hw=1` | 不初始化 hwbp/hook 子系统 |
| `disable_gyro=1` | 陀螺仪命令返回 `-EOPNOTSUPP` |
| `disable_hide=1` | 进程隐藏命令返回 `-EOPNOTSUPP` |
| `disable_touch=1` | 触摸命令返回 `-EOPNOTSUPP` |

注意：不要在确认稳定前把 `insmod` 放进开机脚本或 Magisk 模块，否则 panic
会变成 bootloop。

## 真机测试结果（2026-12-05，OnePlus KB2000 / Android 17 / KernelSU）

测试程序：`nb9/test/nb9_probe.c`（静态 ARM64），已推到手机
`/data/local/tmp/nb9_probe`。

```text
basic : PROBE/GETPID/MEMORY/BASE/TOUCH/GYRO/HIDE 全部 OK
hwbp  : 数据监视点命中 1 次，hit_addr/pc 正确
hook  : 执行断点命中，HOOK_READREG x0 = 0x12345678
hookf3: 模式 4 三元组写 x3/x4/x5，目标函数返回预期异或值
fpreg : HWBP FP 改写 v0=1.5，目标函数 fp_target(0.25) 返回 3.0
brk   : BRK 命令组命中，x0 = 0x55
all   : 以上全部重复执行通过
unhook: 606 返回 0，之后 HOOK_STATUS 返回 -ENOTTY，rmmod 仍可正常卸载
rmmod : 正常卸载，无 BUG/WARNING/CFI/Oops/panic
```

修复记录：

1. 旧版 panic 的 pstore 原因为
   `Kernel panic - not syncing: CFI failure (target: kallsyms_lookup_name...)`，
   调用栈在 `nb9_hw_init`。已对 `nb9_kallsyms()` 等运行时函数指针加
   `__nocfi`。
2. 第二次 `hide_process` 曾因 `unregister_kretprobe()` 后无法重新注册
   `next_tgid` 而返回 `-EINVAL`。现在 kretprobe 首次注册后保留到模块卸载，
   `recover_process` 只清隐藏 pid。
3. perf/hide/gyro 的 kprobe 改为首次使用才注册，加载模块本身只装 ioctl
   kprobe。

最终测试通过的模块 sha256：

```text
2d660024b3f762562513f4571cb68bac12e31429402fb2d46feb47df2b0731d9
```

### 开机自动加载（可选，已测试稳定后再做）

KernelSU/Magisk 可用 `/data/adb/service.d/nb9.sh`：

```sh
#!/system/bin/sh
insmod /data/adb/nb9_driver.ko
```

把 `nb9_driver.ko` 放到 `/data/adb/`，`chmod 755 /data/adb/service.d/nb9.sh`。
调试期先手动 `insmod`，不要开机自启。
