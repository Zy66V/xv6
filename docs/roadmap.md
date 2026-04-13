# xv6-riscv 毕业设计路线图

## 1. 设计目标

本仓库以 MIT 6.828/6.1810 2024 版 `xv6-riscv` 为基线，按照“先完成文件系统实验之前的关键内核能力，再并行接入 ext2，最后逐步集成”的路线推进毕业设计。整体目标包括：

1. 梳理并增强 RISC-V 平台上的启动、进程、虚拟内存与中断路径。
2. 完成 syscall、pgtbl、traps、cow、lock、net 等实验对应的核心能力。
3. 在不破坏 xv6 原生文件系统的前提下，以并行模块方式移植 ext2。
4. 为毕业设计展示沉淀工程化文档、脚本、测试与提交历史。

## 2. 阶段划分

### 阶段 0：工程基线初始化
- 目标：整理工程目录、建立路线图、补充基础检查脚本。
- 输出：`docs/roadmap.md`、`scripts/check.sh`、基础目录说明。

### 阶段 1：完成 util 实验
- 目标：补齐 `sleep`、`pingpong`、`primes`、`find`、`xargs` 五个用户态程序。
- 重点：管道、`fork/exec/wait`、目录遍历、命令组合和 xv6 用户程序风格。

### 阶段 2：启动 / 进程 / 虚拟内存 / trap 路径梳理
- 目标：补中文注释，梳理关键执行路径，引入统一 DEBUG 开关。
- 重点：`entry -> start -> main`、`allocproc/fork/scheduler`、页表与 trap 路径。

### 阶段 3：syscall 能力整理
- 目标：完成或整理 `trace`，沉淀系统调用扩展模板。
- 重点：用户态声明、`usys.pl`、`syscall.c` 分发、内核实现与状态继承。

### 阶段 4：pgtbl 能力强化
- 目标：完成 `USYSCALL`、`vmprint/kpgtbl`、superpage 等能力。
- 重点：用户页表建立/销毁、共享映射、页复制与释放路径。

### 阶段 5：traps 能力强化
- 目标：实现 `backtrace`、`sigalarm/sigreturn`，强化 trap 诊断。
- 重点：`trap.c`、`trampoline.S`、panic 现场分析。

### 阶段 6：COW
- 目标：完成标准写时复制 fork，建立 page fault 写路径。
- 重点：`uvmcopy`、`usertrap`、`kalloc/kfree` 引用计数。

### 阶段 7：net
- 目标：完成网络实验，保持与 ext2 主线解耦。
- 重点：驱动与协议路径局部化，不污染文件系统设计。

### 阶段 8：lock 与 buffer cache 重构
- 目标：降低锁竞争，整理 `bio.c`，为 ext2 缓冲系统预留接口。
- 重点：缓存查找、分配/淘汰、锁粒度、生命周期、预读/延迟写钩子。

### 阶段 9：ext2 最小只读挂载原型
- 目标：并行新增 ext2 模块，识别 superblock、根 inode 与目录项。
- 重点：`ext2_read_super()`、`ext2_iget()`、`ext2_lookup()`。

### 阶段 10：ext2 inode / 目录 / 路径解析 / 读路径
- 目标：完成 inode 生命周期、目录查找、路径解析、文件读路径。
- 重点：`ext2_namei`、`ext2_readi`、直接块与一级间接块。

### 阶段 11：ext2 用户接口 / 写路径 / 预读 / 延迟写
- 目标：接入用户接口，支持读写、目录遍历、统计、缓存增强。
- 重点：缓冲块状态机、显式 flush/sync、一致性顺序与压力测试。

## 3. 关键源码文件

当前阶段优先关注以下基础文件，它们也是后续文档与注释增强的主轴：

| 文件 | 作用 | 与 ext2 的关系 |
| --- | --- | --- |
| `kernel/entry.S` | RISC-V 入口，建立最早期执行环境 | 理解启动链路，便于说明系统基线 |
| `kernel/start.c` | 早期硬件初始化与 `main()` 过渡 | 解释从 M/S 模式切换到内核主流程 |
| `kernel/main.c` | 内核主初始化流程 | 为后续挂载、缓存初始化预留接入点 |
| `kernel/proc.c` | 进程创建、调度、退出、等待 | syscall、trap、COW 的核心状态机 |
| `kernel/vm.c` | 页表建立、地址空间管理、拷贝 | COW 与共享映射的核心基础 |
| `kernel/trap.c` | 系统调用、异常、中断入口 | page fault、sigalarm、COW 的关键链路 |
| `kernel/kalloc.c` | 物理页分配与释放 | superpage、COW 引用计数与缓存设计基础 |
| `kernel/bio.c` | buffer cache | 后续 ext2 block cache、预读、延迟写的核心落点 |
| `kernel/fs.c` | xv6 原生文件系统 inode / 目录层 | 作为 ext2 并行实现的对照参考 |
| `kernel/file.c` | 打开文件抽象与 file table | ext2 接入用户接口时的重要桥梁 |
| `kernel/sysfile.c` | 文件系统相关系统调用 | ext2 用户接口扩展的主要入口 |

## 4. 测试方式

### 4.1 基线检查

阶段 0 开始统一使用 `scripts/check.sh` 进行最小健康检查，默认执行：

1. `make clean`
2. `make`
3. QEMU 最小启动检查，验证是否出现：
   - `xv6 kernel is booting`
   - `init: starting sh`

日志输出默认写入 `reports/check/`。

### 4.2 阶段测试策略

- 阶段 1：通过 `LAB=util make grade` 或等效 util 测试。
- 阶段 2：以可编译、可启动、DEBUG 默认关闭为主。
- 阶段 3：通过 syscall/trace 相关测试。
- 阶段 4：通过 `pgtbltest` 等相关测试。
- 阶段 5：通过 traps 相关测试。
- 阶段 6：必须通过 `cowtest` 与 `usertests -q` 或等效测试。
- 阶段 7：通过 net 相关测试。
- 阶段 8：通过 lock 相关测试与基础回归。
- 阶段 9-11：在新增 ext2 用户态测试的基础上，保留 xv6 原生回归测试。

## 5. 分支与提交建议

建议采用“主线稳定 + 阶段分支”的方式推进：

1. `main` 或 `master` 保持可构建、可启动。
2. 每个阶段使用单独分支，例如：
   - `phase0-baseline`
   - `phase1-util`
   - `phase2-boot-proc-vm-trap`
   - `phase3-syscall`
   - `phase4-pgtbl`
   - `phase5-traps`
   - `phase6-cow`
   - `phase7-net`
   - `phase8-lock-bcache`
   - `phase9-ext2-ro`
   - `phase10-ext2-read-path`
   - `phase11-ext2-write-cache`
3. 每个阶段至少形成一个可独立说明的提交；若阶段较大，可细分多个小提交，但必须保证阶段结束时：
   - 能编译
   - 能启动
   - 能说明设计目的与流程
   - 有对应中文文档

## 6. 当前阶段约束

阶段 0 只做工程基线初始化，不修改内核语义，不提前接入任何 ext2 功能，不删除 xv6 原生文件系统实现。
