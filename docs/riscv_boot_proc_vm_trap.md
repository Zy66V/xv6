# RISC-V 启动、进程、虚拟内存与 Trap 路径说明

## 1. 设计目的

本阶段的目标不是改写 xv6 的核心机制，而是把“从上电到 shell”的关键链路梳理清楚，并在代码中补上可维护的中文注释和默认关闭的调试开关。这样做有四个直接收益：

1. 后续实现 syscall、pgtbl、traps、COW 时，可以直接站在已经理清的控制流上做增量修改。
2. 毕业设计答辩时，可以按启动、进程、页表、trap 四条主线解释系统如何真正跑起来。
3. 后续接入 ext2 时，可以明确知道哪些初始化点、哪些地址空间结构、哪些异常路径可以安全复用。
4. DEBUG 开关提前统一，后续定位 page fault、fork/exec/exit、地址空间切换问题时不需要临时散落打印。

## 2. 关键数据结构

### 2.1 启动阶段

- `stack0[4096 * NCPU]`
  由 [kernel/start.c](/home/zy/xv6-labs-2024/kernel/start.c) 定义，为每个 hart 提供早期栈。
- `kernel_pagetable`
  由 [kernel/vm.c](/home/zy/xv6-labs-2024/kernel/vm.c) 构造，是所有 hart 进入内核态后的基础页表。

### 2.2 进程阶段

- `struct proc`
  位于 [kernel/proc.h](/home/zy/xv6-labs-2024/kernel/proc.h)，保存进程状态、页表、trapframe、打开文件和当前目录等信息。
- `struct context`
  用于 `swtch()` 在两个内核上下文之间切换，是调度器保存内核寄存器的最小集合。
- `struct cpu`
  保存每个 hart 当前正在运行的进程和调度器上下文。

### 2.3 虚拟内存阶段

- `pagetable_t`
  xv6 的 Sv39 三级页表根指针。
- `pte_t`
  页表项，既可以指向下一级页表，也可以是叶子映射。
- `TRAMPOLINE`
  用户页表最顶端的一页，映射到 [kernel/trampoline.S](/home/zy/xv6-labs-2024/kernel/trampoline.S)。
- `TRAPFRAME`
  位于 `TRAMPOLINE` 下方一页，每个进程各自拥有一页物理内存，但映射到相同虚拟地址。

### 2.4 Trap 阶段

- `struct trapframe`
  保存用户寄存器、内核页表地址、内核栈顶、`usertrap()` 入口等信息。
- `ticks`
  时钟节拍计数器，由 timer interrupt 驱动，供 `sleep()` 和时间片让出使用。

## 3. 从上电到 shell

### 3.1 `entry -> start -> main`

1. QEMU 把内核装载到物理地址 `0x80000000`，所有 hart 从 [kernel/entry.S](/home/zy/xv6-labs-2024/kernel/entry.S) 的 `_entry` 开始执行。
2. `_entry` 根据 `mhartid` 选择 `stack0` 中当前 hart 的早期栈，然后跳入 `start()`。
3. `start()` 仍运行在 M mode，它完成：
   - 把 `mstatus.MPP` 设为 S mode
   - 把 `mepc` 设为 `main`
   - 暂时关闭分页
   - 把异常和中断委托给 S mode
   - 配置 PMP，让 S mode 能访问全部物理内存
   - 初始化 `stimecmp` 定时器中断
   - 把 `mhartid` 写入 `tp`
4. `mret` 之后，控制流进入 [kernel/main.c](/home/zy/xv6-labs-2024/kernel/main.c) 的 `main()`。
5. hart0 完成全局初始化：
   - 控制台
   - 物理页分配器
   - 内核页表
   - 进程表
   - trap 向量
   - PLIC
   - buffer cache / inode table / file table
   - virtio 磁盘
   - 第一个用户进程 `userinit()`
6. 其他 hart 等待 `started=1` 后，只完成本地分页和 trap/PLIC 初始化，再进入 `scheduler()`。

### 3.2 `userinit()` 到 shell

1. `userinit()` 在 [kernel/proc.c](/home/zy/xv6-labs-2024/kernel/proc.c) 中创建第一个 `struct proc`。
2. `uvmfirst()` 把 `initcode[]` 装载到用户地址 0。
3. `trapframe->epc = 0`，`trapframe->sp = PGSIZE`，意味着首次返回用户态时从地址 0 开始执行。
4. `scheduler()` 选择该进程运行。
5. 子进程第一次被调度时会先进入 `forkret()`，随后调用 `usertrapret()`。
6. `usertrapret()` 配置 `stvec/sepc/sstatus/satp`，跳入 trampoline 的 `userret`。
7. `initcode` 最终执行 `exec("/init")`，`/init` 再拉起 `sh`，于是 shell 出现。

## 4. 从用户态系统调用到返回用户态

### 4.1 用户态进入内核

1. 用户程序执行 `ecall`。
2. CPU 根据当前 `stvec` 跳到 trampoline 的 `uservec`。
3. `uservec` 完成三件事：
   - 把用户寄存器保存到 `TRAPFRAME`
   - 从 `trapframe` 里取出内核栈、内核页表和 `usertrap()` 地址
   - 切换到内核页表并跳转到 `usertrap()`

### 4.2 `usertrap()` 分发

在 [kernel/trap.c](/home/zy/xv6-labs-2024/kernel/trap.c) 中，`usertrap()` 会：

1. 先保存 `sepc` 到 `p->trapframe->epc`
2. 判断 `scause`
3. 如果是 `ecall`：
   - 检查进程是否已被 kill
   - 把 `epc` 前移 4 字节，跳过 `ecall`
   - 开中断
   - 调用 `syscall()`
4. 如果是设备中断，则通过 `devintr()` 处理
5. 如果都不是，则说明是异常，例如 page fault 或非法指令，此时打印关键寄存器并杀死进程

### 4.3 返回用户态

1. `usertrapret()` 关闭中断，避免切换窗口期被错误地送回 `kerneltrap()`
2. 把 `stvec` 改回 trampoline 的 `uservec`
3. 在 `trapframe` 中写入下一次 trap 需要的内核信息：
   - `kernel_satp`
   - `kernel_sp`
   - `kernel_trap`
   - `kernel_hartid`
4. 设置 `sstatus` 和 `sepc`
5. 跳转到 trampoline 的 `userret`
6. `userret` 切换回用户页表、恢复用户寄存器，最后执行 `sret`

## 5. fork / exec / sbrk / page fault 链路

### 5.1 `fork`

1. `fork()` 调用 `allocproc()` 拿到新 `proc`
2. `uvmcopy()` 复制父进程全部用户页
3. 复制 trapframe，使子进程从与父进程相同的用户现场继续执行
4. 把子进程返回值寄存器 `a0` 改成 0
5. 复制打开文件和 cwd
6. 建立父子关系并把子进程标记为 `RUNNABLE`

当前阶段的 `fork` 仍然是真复制，这正是后续 COW 重构的目标入口。

### 5.2 `exec`

1. `sys_exec()` 先把用户态 `argv` 拷到内核
2. `exec()` 解析路径，读取 ELF 头和 program header
3. 用新的页表重新建立用户地址空间
4. 为用户栈分配 `USERSTACK + 1` 页，并用 `uvmclear()` 留出 guard page
5. 把参数字符串和 `argv[]` 指针压入新用户栈
6. 原子替换 `p->pagetable`、`p->sz`、`trapframe->epc`、`trapframe->sp`

### 5.3 `sbrk`

1. `sys_sbrk()` 先保存旧堆顶 `addr = p->sz`
2. 调用 `growproc(n)`
3. `growproc()` 根据 `n` 的正负决定：
   - `uvmalloc()` 扩展地址空间
   - `uvmdealloc()` 回收地址空间
4. `sys_sbrk()` 返回旧堆顶地址，符合 Unix 语义

### 5.4 page fault

当前阶段还没有 lazy allocation 或 COW，因此 page fault 主要表现为“异常路径”而不是“可恢复路径”：

1. 用户访问不存在或权限不符的页
2. CPU 把异常送到 `uservec -> usertrap()`
3. `usertrap()` 发现 `scause` 是 instruction/load/store page fault
4. 在 DEBUG 打开时输出 `scause/sepc/stval/pid`
5. 默认行为是标记进程为 killed，并在返回路径上退出

这条链路会在后续 traps/COW 阶段升级为真正的恢复性路径。

## 6. 统一 DEBUG 开关

本阶段新增 [kernel/debug.h](/home/zy/xv6-labs-2024/kernel/debug.h)，采用按位分类、编译期开关的方式：

- `DBG_BOOT`：hart 启动与调度入口
- `DBG_TRAP`：trap / interrupt 类型
- `DBG_VM`：页表与 page fault 相关信息
- `DBG_PROC`：fork / exec / exit / wait

默认：

- `KDEBUG_FLAGS = 0`
- 所有调试输出关闭，不影响实验测试

示例打开方式：

```bash
make clean
make XCFLAGS=-DKDEBUG_FLAGS=DBG_ALL
```

## 7. 与后续 ext2 的关系

这一阶段虽然还没写 ext2，但已经把 ext2 会依赖的“系统地基”梳理清楚了：

1. 启动路径明确了将来 ext2 初始化最安全的接入点仍然是 `main()` 和 `forkret()/fsinit()` 这类已存在阶段边界。
2. `struct proc`、`trapframe`、用户页表和 `copyin/copyout/copyinstr` 的关系已经清楚，后续扩展 ext2 系统调用时可以直接复用。
3. page fault 目前只是“终止路径”，这为后续 COW 和更复杂缓存一致性问题提供了清晰的对比基线。
4. trampoline 和 trapframe 的映射关系说明了“用户态接口进入内核”的固定入口，后续任何 ext2 用户接口本质上都要走这条 trap 返回链路。

换句话说，阶段 2 的价值在于：先把内核最关键的控制流讲明白，后续 ext2 的每一步改动才能知道自己落在什么位置、为什么安全、出了问题该从哪里观察。
