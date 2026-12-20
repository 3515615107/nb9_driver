# NB9 内核模块使用说明

- 文档日期：2026-12-05
- 模块：`nb9_driver.ko`
- 测试机型：OnePlus KB2000（OnePlus 8T），Android 17，KernelSU root
- 测试内核：`4.19.325-cip137-st21-perf-g9a15643e7397`
- 编译内核源码：`android_kernel_oneplus_sm8250`（使用其已构建的 `out/`）
- 编译工具链：`clang-r596125`（Clang 22.0.2）
- 最终测试通过模块 sha256：`2d660024b3f762562513f4571cb68bac12e31429402fb2d46feb47df2b0731d9`

---

## 1. 概述

本模块按当前目录 `kernel.h` 的 NB9 ABI（ioctl 命令 601–630）实现，
通过 `ioctl(0, cmd, arg)` 与用户态客户端通信。

核心设计：

- 在 `__arm64_sys_ioctl` 上挂 kprobe；
- 命令号在 601–630 时，把 `regs->pc` 重定向到模块内处理函数；
- 其他 ioctl 原样放行；
- 处理函数运行在正常、可睡眠的系统调用上下文，可执行内存访问、perf 事件、
  kprobe 注册等操作。

没有直接改 `sys_call_table`，因为该内核启用了 CFI jump table，
`el0_svc_common()` 会校验 syscall 目标必须位于 syscall CFI jump table 范围内；
直接替换表项会触发 `CFI failure` panic。

---

## 2. 交付文件

### 主机（Debian）

| 路径 | 说明 |
| --- | --- |
| `./nb9_driver.ko` | 最终测试通过的模块 |
| `./build.sh` | 编译脚本 |
| `./nb9/` | 模块源码目录 |
| `./nb9/nb9.h` | 命令号、ABI 结构体、函数声明 |
| `./nb9/main.c` | ioctl 入口重定向、init/unhook、模块参数 |
| `./nb9/mem.c` | 内存读写、模块基址、GETPID |
| `./nb9/hwbp.c` | HWBP / HOOK / BRK 的 perf 实现 |
| `./nb9/hide.c` | `/proc` 进程隐藏 |
| `./nb9/gyro.c` | 陀螺仪 IIO/input hook |
| `./nb9/touch.c` | 触摸注入 |
| `./nb9/Makefile` | 外部模块构建 |
| `./nb9/README.md` | 开发/测试记录 |
| `./nb9/test/nb9_probe.c` | 真机测试客户端源码 |
| `./nb9/test/nb9_probe` | 静态 ARM64 测试程序 |
| `./kernel.h` | 用户提供的 ABI 头文件（未修改） |

### 手机

测试时使用的路径：

```text
/data/local/tmp/nb9_driver.ko
/data/local/tmp/nb9_probe
```

说明：测试完成后手机上该 `.ko` 可能已被移动/删除，主机上的
`./nb9_driver.ko` 始终是最终版本。

---

## 3. 编译

GitHub Actions 中运行 **Build nb9_driver** 工作流即可一键编译并上传 `nb9_driver.ko` 产物。

本地编译：

```sh
cd ./nb9
export PATH="$HOME/clang-r596125/bin:$PATH"
make
```

或者：

```sh
./build.sh
```

Makefile 内部执行：

```sh
make -C $HOME/android_kernel_oneplus_sm8250 \
     M=./nb9 \
     O=$HOME/android_kernel_oneplus_sm8250/out \
     ARCH=arm64 LLVM=1 \
     CLANG_LTO_FULL=1 CLANG_BOLT=1 CLANG_PGO=1 CLANG_MLGO=1 \
     modules
```

要求：

- 手机内核必须由同一棵源码、同一工具链构建；
- 内核 `out/` 中已有 `vmlinux`、`Module.symvers`、`include/generated/`；
- 如果手机内核更新/OTA，必须重新编译模块，否则可能出现
  `modversions`/CFI 类型哈希不匹配。

---

## 4. 加载与卸载

### 加载

```sh
su -c 'insmod /data/local/tmp/nb9_driver.ko'
```

确认：

```sh
su -c 'lsmod | head'
su -c 'dmesg | tail -20'
```

正常加载日志应包含：

```text
nb9: stage 1: resolve kallsyms_lookup_name
nb9: stage 2: hwbp/hook init
nb9: stage 3: gyro init
nb9: stage 4: hide init
nb9: stage 5: touch init
nb9: stage 6: ioctl hook init
nb9: ioctl hook installed
nb9: loaded
```

### 卸载

```sh
su -c 'rmmod nb9_driver'
```

当前测试手机上模块处于加载状态；不再需要时执行上面的 `rmmod`。

### 自动加载（可选，稳定后再做）

KernelSU / Magisk 模块目录示例：

```text
/data/adb/modules/nb9/
  module.prop
  nb9_driver.ko
  service.sh
```

`module.prop`：

```text
id=nb9
name=NB9 driver
version=1.0
versionCode=1
author=NB9
description=NB9 kernel module
```

`service.sh`：

```sh
#!/system/bin/sh
insmod /data/adb/modules/nb9/nb9_driver.ko
```

权限：

```sh
chmod 755 /data/adb/modules/nb9/service.sh
```

注意：如果内核升级或模块损坏，自动加载可能导致 bootloop。调试期请手动
`insmod`；出现问题时进 recovery 删除 `/data/adb/modules/nb9`。

---

## 5. 客户端断点方案选择（重要）

客户端菜单：

```text
[PTE断点(模式1) > 页封锁BRK(模式2) > 硬件断点(模式3)]
```

**请选择 3（硬件断点）。**

原因：

- 本模块的 609–613、615–619、622–627 全部基于 ARM64 perf 硬件断点实现；
- 模式 1 的真实 PTE 页表重映射、模式 2 的页保护/BRK 指令处理没有实现，
  当前只是部分命令语义模拟；
- 模式 3 对应的 HWBP 功能已完整真机测试通过。

固定方案：

```sh
mkdir -p iUi-Data
echo 3 > iUi-Data/BPMode_RT
```

或在菜单直接输入 `3`。

硬件断点槽位有限，ARM64 通常最多：

- 4 个数据断点（R/W/RW）
- 4 个执行断点（X）

HOOK / BRK / HWBP 共用这些槽位；一次挂太多会失败。

---

## 6. 命令与实现状态

| 命令 | 名称 | 状态 |
| --- | --- | --- |
| 601 | READ | 已实现/真机通过 |
| 602 | WRITE | 已实现/真机通过 |
| 603 | BASE | 已实现/真机通过 |
| 604 | GETPID | 已实现/真机通过 |
| 605 | HIDE_PROCESS | 已实现/真机通过 |
| 606 | UN_HOOK | 已实现/真机通过 |
| 607 | RECOVER_PROCESS | 已实现/真机通过 |
| 608 | GYRO | 命令实现/钩子注册正常；传感器实际效果取决于机型 |
| 609 | HWBP_ADD | 已实现/真机通过 |
| 610 | HWBP_GET_HITS | 已实现/真机通过 |
| 611 | HWBP_ENABLE | 已实现 |
| 612 | HWBP_CLEAR | 已实现/真机通过 |
| 613 | HWBP_DISABLE | 已实现/真机通过 |
| 614 | UPDATE_TRACKING | 保存 x/y/z，不产生额外动作 |
| 615 | HOOK_ATTACH | 已实现/真机通过 |
| 616 | HOOK_DETACH | 已实现/真机通过 |
| 617 | HOOK_SET_ROT | 模式 2/4 可用；模式 3 为空操作 |
| 618 | HOOK_STATUS | 已实现/真机通过 |
| 619 | HOOK_READREG | 已实现/真机通过 |
| 620 | READ_SAFE | 同 READ |
| 621 | WRITE_SAFE | 同 WRITE |
| 622 | BRK_ADD | 用硬件执行断点实现/真机通过 |
| 623 | BRK_GET_HITS | 已实现/真机通过 |
| 624 | BRK_ENABLE | 已实现 |
| 625 | BRK_CLEAR | 已实现/真机通过 |
| 626 | BRK_DISABLE | 已实现/真机通过 |
| 627 | BRK_UPDATE_TRACKING | 同 614，仅保存 |
| 628 | TOUCH_INIT | 已实现/真机通过 |
| 629 | TOUCH_EVENT | 已实现/真机通过 |
| 630 | TOUCH_DESTROY | 已实现/真机通过 |

---

## 7. 各功能实现说明

### 7.1 ioctl 入口

- kprobe：`__arm64_sys_ioctl`
- pre_handler 从 `x0` 指向的 EL0 `pt_regs` 读取 `cmd`；
- 601–630：`try_module_get(THIS_MODULE)` 后把 PC 重定向到
  `nb9_sys_ioctl_entry()`；
- 其他命令：返回 0，原函数继续执行；
- 入口函数执行完 `module_put()` 后返回，调用方 `el0_svc_common()`
  直接把返回值写回用户寄存器。
- 运行时 `kallsyms_lookup_name`、`find_ge_pid`、FPSIMD 函数指针
  都加了 `__nocfi`，避免 CFI 校验 panic。

### 7.2 内存 / 基址 / PID

- READ/WRITE：`access_process_vm()`；
  - 写：`FOLL_FORCE | FOLL_WRITE`
  - 读：`FOLL_FORCE`
  - 单次上限 16 MiB
- BASE：遍历目标 `mm->mmap`，按 `vm_file` dentry 名匹配；
  `base = vm_start - (vm_pgoff << PAGE_SHIFT)`；
  `index` 选择去重排序后的第 N 个基址。
- GETPID：按 `comm` 前缀匹配；Android 进程名超过 15 字符会被截断。

### 7.3 硬件断点 HWBP

- 使用 perf `PERF_TYPE_BREAKPOINT` 用户断点；
- 类型：R=1、W=2、RW=3、X=4；
- 数据断点长度 1/2/4/8，地址按长度对齐；
- 执行断点长度固定 4；
- 每个断点保存最近 16 条命中记录（tid、地址、时间、x0–x30/sp/pc/pstate）；
- `HW_BP_INFO` 支持命中时改写 GP/FP 寄存器；
- 每个事件使用 `perf_event_output_forward.cfi_jt` 作为 overflow handler，
  使 arm64 `breakpoint_handler()` 按默认处理器进行单步，避免执行断点反复触发；
- 在 `perf_event_output_forward` 上挂 kprobe，命中时拿到目标 `pt_regs`，
  完成记录和寄存器改写；
- 该 kprobe 在首次使用 HWBP/HOOK 时才注册，模块加载阶段不碰 perf 热路径。

### 7.4 HOOK / PTE 命令

客户端的 “Pte” 命名来自原版页表 hook 方案；本模块用硬件执行断点实现：

- `HOOK_ATTACH`：在 `target_addr` 创建执行断点；
- `HOOK_SET_ROT`：
  - `rot[2] == 2`：捕获寄存器，`HOOK_READREG` 可读；
  - `rot[2] == 4`：按 `stack_rot` 三元组
    `(寄存器索引, 值, 宽度)` 改写 GP/FP 寄存器；
  - `rot[2] == 3`：`PteKernelCopy` 模式，当前为空操作。
- `HOOK_STATUS`：返回 active/armed/pid/addr/rot/hit_count/captured_x0；
- `HOOK_DETACH`：释放执行断点。

#### 为什么 `PteKernelCopy` 是空操作

原版 PTE hook 需要把目标地址附近的原指令/数据复制到内核 trampoline 页，
`extra_offset`、`skip_bytes` 很可能就是这次拷贝的源偏移和长度。

本模块不修改代码页、不建 trampoline，而是用硬件执行断点 + 内核单步执行
原指令，因此不需要这次拷贝。ABI 又没有说明源/目标/方向，盲目实现可能
写坏内核或目标进程，所以模式 3 保持安全空操作：

- 命令返回 0；
- hook 仍会挂上、命中、计数；
- 但不执行数据拷贝。

如果客户端确实依赖这个副作用，需要提供调用点和预期语义后再实现。

`UpdateTrackingData`（614/627）目前只保存 x/y/z，不产生额外动作。

### 7.5 BRK 命令

622–627 复用执行断点引擎（perf 硬件执行断点），不是在目标代码里写
`BRK` 指令，也不是页封锁 BRK。命中记录、寄存器改写、使能/禁用/清空
均可正常工作。

### 7.6 触摸

- `TOUCH_INIT`：保存分辨率，查找真实多点触摸屏；
- 找不到真实设备时注册虚拟 input 设备 `nb9_touch`；
- `TOUCH_EVENT`：DOWN / MOVE / UP，支持最多 10 个 slot；
- 坐标按 `max_x/max_y` 缩放到触摸屏 ABS 范围；
- `TOUCH_DESTROY`：释放所有 slot，注销虚拟设备。

### 7.7 陀螺仪

- 支持两条路径：
  - `iio_push_to_buffers`（IIO 陀螺仪 scan buffer，s16 x/y/z）
  - `input_event`（ABS_RX/RY/RZ，设备名包含 gyro）
- 客户端浮点参数转 Q16.16 定点，内核不执行浮点指令；
- IIO/input kprobe 在首次 enable 时注册，disable 时注销。

限制：OnePlus 8T（sm8250）的传感器数据主要走 SSC/ADSP，内核里没有
完整的 IIO/input 陀螺仪数据路径，`OP_CMD_GYRO` 可能返回成功但游戏中
看不到实际效果。需要在目标游戏中实测。

### 7.8 隐藏进程

- 首次 `HIDE_PROCESS` 时注册 `next_tgid` kretprobe；
- 返回处理里发现隐藏 tgid 时，用 `find_ge_pid` 跳到下一个进程；
- `RECOVER_PROCESS` 只清除隐藏 tgid，kretprobe 保留到模块卸载；
- 原因：该内核上 `unregister_kretprobe()` 后再次注册会返回 `-EINVAL`；
- 只影响 `/proc` readdir（`ps`/`pidof`），不影响直接访问 `/proc/<pid>`。

### 7.9 UNHOOK

`OP_CMD_UN_HOOK (606)`：

- 注销 ioctl kprobe、perf kprobe、hide kretprobe、gyro kprobe；
- 释放所有 perf 事件；
- 注销虚拟触摸设备；
- 之后 `Probe()`/`HOOK_STATUS` 返回 `-ENOTTY`（驱动不再响应）；
- 模块仍可正常 `rmmod`。

---

## 8. 模块参数与分阶段调试

加载时可传参数：

| 参数 | 作用 |
| --- | --- |
| `safe=1` | 只解析 kallsyms 并返回，不装任何 hook |
| `debug=1` | 每条 601–630 命令打印 `nb9: redirect/entry` |
| `disable_ioctl=1` | 不安装 ioctl kprobe |
| `disable_hw=1` | 不初始化 hwbp/hook 子系统 |
| `disable_gyro=1` | 陀螺仪命令返回 `-EOPNOTSUPP` |
| `disable_hide=1` | 进程隐藏命令返回 `-EOPNOTSUPP` |
| `disable_touch=1` | 触摸命令返回 `-EOPNOTSUPP` |

示例：

```sh
su -c 'insmod /data/local/tmp/nb9_driver.ko safe=1'
su -c 'insmod /data/local/tmp/nb9_driver.ko disable_ioctl=1 debug=1'
su -c 'insmod /data/local/tmp/nb9_driver.ko disable_hw=1 disable_gyro=1 disable_hide=1 disable_touch=1 debug=1'
```

---

## 9. Panic / 崩溃排查

### 9.1 抓上次 panic

重启后：

```sh
su -c 'ls -la /sys/fs/pstore/'
su -c 'cat /sys/fs/pstore/console-ramoops* 2>/dev/null'
su -c 'cat /sys/fs/pstore/dmesg-ramoops* 2>/dev/null'
su -c 'cat /proc/last_kmsg 2>/dev/null'
su -c 'dmesg | grep -iE "nb9|CFI|panic|Oops|BUG|Unable to handle"'
```

### 9.2 已修复的 panic

测试中曾出现：

```text
Kernel panic - not syncing: CFI failure (target: kallsyms_lookup_name+0x0/...)
Call trace:
 ...
 nb9_hw_init
```

原因：旧版 `nb9_kallsyms()` 通过普通间接调用执行 `kallsyms_lookup_name`，
被内核 CFI 拦截。已对运行时函数指针调用加 `__nocfi`，并在真机上验证
`basic/hwbp/hook/brk/all/unhook/rmmod` 全部正常。

### 9.3 分阶段定位

1. `safe=1`：只测模块加载 + kallsyms 解析；
2. `disable_ioctl=1`：测子系统初始化；
3. `disable_hw=1 disable_gyro=1 disable_hide=1 disable_touch=1`：只测 ioctl；
4. 完整加载，按 basic → hwbp → hook → brk 逐项测试。

---

## 10. 真机测试结果

测试程序：`./nb9/test/nb9_probe`

| 模式 | 结果 |
| --- | --- |
| `basic` | PROBE / GETPID / 内存读写 / BASE / TOUCH / GYRO / HIDE 全部通过 |
| `hwbp` | 数据监视点命中 1 次，hit_addr/pc 正确 |
| `hook` | 执行断点命中，捕获 x0 = 0x12345678 |
| `hookf3` | 模式 4 写 x3/x4/x5，目标函数返回预期异或值 |
| `fpreg` | FP v0 改写为 1.5，`fp_target(0.25)` 返回 3.0 |
| `brk` | BRK 命令组命中，x0 = 0x55 |
| `all` | 以上全部重复执行通过 |
| `unhook` | 606 返回 0，之后 HOOK_STATUS 返回 ENOTTY，rmmod 正常 |
| `rmmod` | 多次加载/卸载，无 BUG/WARNING/CFI/Oops/panic |

---

## 11. 已知限制

1. **模式 1（真实 PTE 页表 hook）/模式 2（页封锁 BRK）未实现**；请选模式 3。
2. `PteKernelCopy`（模式 3）为空操作。
3. `UpdateTrackingData` 只保存 x/y/z，不产生动作。
4. 622–627 的 “BRK” 实际是硬件执行断点，不是真实 BRK 指令。
5. 硬件断点槽位有限（通常 4 数据 + 4 执行），HOOK/BRK/HWBP 共用。
6. 陀螺仪在 OnePlus 8T 的 SSC/ADSP 架构上可能拦截不到实际数据。
7. hide 只过滤 `/proc` readdir，不隐藏直接 `/proc/<pid>`。
8. 模块无签名；需要 root 和允许模块加载的 SELinux 环境。

---

## 12. 重新编译与版本匹配

```sh
cd ./nb9
export PATH="$HOME/clang-r596125/bin:$PATH"
make
cp nb9_driver.ko ./nb9_driver.ko
```

需要保证：

- 内核源码：`android_kernel_oneplus_sm8250`
- 内核构建目录：`android_kernel_oneplus_sm8250`
- 工具链：`clang-r596125`（Clang 22）
- 手机内核版本与 `out/include/config/kernel.release` 一致

查看版本：

```sh
uname -a
cat /proc/version
```

模块 vermagic：

```text
4.19.325-cip137-st21-perf-g9a15643e7397 SMP preempt mod_unload modversions aarch64
```

---

## 13. 测试客户端

主机源码：

```text
./nb9/test/nb9_probe.c
./nb9/test/nb9_probe
```

手机运行：

```sh
su -c '/data/local/tmp/nb9_probe basic'
su -c '/data/local/tmp/nb9_probe hwbp'
su -c '/data/local/tmp/nb9_probe hook'
su -c '/data/local/tmp/nb9_probe hookf3'
su -c '/data/local/tmp/nb9_probe fpreg'
su -c '/data/local/tmp/nb9_probe brk'
su -c '/data/local/tmp/nb9_probe all'
su -c '/data/local/tmp/nb9_probe unhook'
```
