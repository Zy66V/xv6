# Trap 与中断设计说明

## 设计目的

本阶段的目标是把 xv6-riscv 中 trap、异常和定时器中断的关键路径梳理清楚，并补齐 `traps` 实验要求的两类核心能力：

1. 内核回溯诊断能力：`backtrace()` 与 `panic()` 自动回溯；
2. 用户态周期回调能力：`sigalarm()` / `sigreturn()`。

这两部分一类用于“看清内核当前从哪里来”，一类用于“在用户态定时打断并恢复执行”。前者有助于调试复杂控制流，后者则为后续 COW 缺页处理、缓存周期刷写和延迟任务设计提供了“由 timer interrupt 驱动周期行为”的思路。

## 关键数据结构

### 1. trapframe

`struct trapframe` 位于每个进程自己的 `TRAPFRAME` 映射页中，由 `trampoline.S` 在用户态 trap 进入内核时保存全部关键寄存器。  
`usertrapret()` 返回用户态时，会再次依赖这个结构恢复寄存器并执行 `sret`。

### 2. alarm 相关字段

本阶段在 `struct proc` 中加入了以下字段：

- `alarm_interval`：触发周期，单位为 timer tick
- `alarm_ticks`：自上次触发后累计的 tick 数
- `alarm_active`：当前是否已经进入用户 handler，防止重入
- `alarm_handler`：用户态 handler 地址
- `alarm_tf`：进入 handler 前保存的用户寄存器现场

这些字段共同构成一个简单的“用户态定时回调状态机”。

## 执行流程

### 1. usertrap / kerneltrap / devintr 的职责边界

- `usertrap()`：处理来自用户态的系统调用、异常和中断，是用户态 trap 的总入口
- `kerneltrap()`：处理内核态发生的中断或异常
- `devintr()`：只负责识别和分发设备中断、时钟中断，不负责系统调用与用户态返回

这种划分的好处是：异常分类清晰，用户态与内核态的保存/恢复逻辑不会混在一起。

### 2. 从用户态到内核态，再返回用户态

典型路径如下：

1. 用户态执行 `ecall` 或遇到异常/中断
2. CPU 跳到 `trampoline.S:uservec`
3. `uservec` 把用户寄存器保存到 `TRAPFRAME`
4. `uservec` 切换到内核页表与内核栈
5. 跳转到 `usertrap()`
6. `usertrap()` 调用 `syscall()` 或 `devintr()`
7. `usertrapret()` 准备返回现场
8. 跳到 `trampoline.S:userret`
9. `userret` 恢复用户寄存器并执行 `sret`

### 3. backtrace 的实现路径

`backtrace()` 通过读取当前内核栈帧指针 `s0/fp` 沿栈帧链向上回溯：

1. 通过 `r_fp()` 读取当前帧指针
2. 由于 xv6 每个内核栈只有一页，因此把回溯范围限制在当前栈页
3. 每次读取：
   - `fp - 8` 处的返回地址
   - `fp - 16` 处的上一层帧指针
4. 直到离开当前栈页为止

`panic()` 会在打印 panic 信息后自动调用 `backtrace()`，这样一旦出现内核崩溃，控制台就能直接看到关键调用链。

### 4. sigalarm / sigreturn 的执行流程

注册阶段：

```c
sigalarm(interval, handler);
```

内核在 `sys_sigalarm()` 中记录周期和 handler 地址，并清零累计 tick 计数。

触发阶段：

1. `usertrap()` 调用 `devintr()`
2. `devintr()` 识别为 timer interrupt，返回 `2`
3. `usertrap()` 检查当前进程是否注册了 alarm
4. 若已注册且当前不在 handler 中：
   - `alarm_ticks++`
   - 当 `alarm_ticks >= alarm_interval` 时触发
5. 触发时：
   - 将当前 `trapframe` 复制到 `alarm_tf`
   - 设置 `alarm_active = 1`
   - 把 `trapframe->epc` 改成用户 handler 地址

这样当 `usertrapret()` 返回用户态时，CPU 实际会先执行用户自定义 handler。

返回阶段：

```c
sigreturn();
```

`sys_sigreturn()` 会：

1. 把 `alarm_tf` 复制回 `trapframe`
2. 清除 `alarm_active`
3. 返回被中断现场中的 `a0`

这样可以保证被中断代码的寄存器语义不被破坏，尤其是 `alarmtest` 中专门检查的 `a0`。

## DEBUG 与诊断增强

本仓库已经在阶段 2 引入统一 `KDBG()` 调试框架，本阶段继续复用：

- `DBG_TRAP`：输出 syscall、unexpected scause、alarm 触发与返回信息
- `DBG_VM`：输出 page fault 关键信息

当前特别增强了以下场景的信息：

- page fault：打印 `scause/sepc/stval/pid`
- illegal instruction：通过 `scause` 名称识别并纳入统一 trap 诊断
- unexpected scause：打印更完整上下文
- `sigalarm/sigreturn`：可在 DEBUG 模式下看到 handler 投递与恢复点

默认 `KDEBUG_FLAGS=0`，因此不会影响测试输出。

## 与后续 COW 的关系

本阶段虽然还没有实现 COW，但已经把“异常触发 -> 进入 `usertrap()` -> 分类处理 -> 修改 `trapframe` -> 返回用户态”的主干链路梳理清楚。  
后续 COW 的写时复制缺页处理，本质上也会落在这条链上，只是触发条件从 timer interrupt 变成了 page fault。

因此，`sigalarm` 和 `sigreturn` 的核心价值不只是完成实验，还帮助我们提前验证了：

- 如何安全地保存一份被打断的用户上下文
- 如何修改 `epc` 把控制流导向另一个入口
- 如何在返回时精确恢复原上下文

这些经验对后续 page fault 恢复路径设计非常直接。

## 与后续 ext2 的关系

trap 子系统本身不直接实现 ext2，但它为 ext2 相关功能提供了基础支撑：

- page fault 诊断能力有助于定位未来 COW 和文件缓存映射问题
- timer interrupt 驱动周期行为的思路，可迁移到未来的 delayed write / flush
- panic backtrace 能帮助定位 ext2 路径解析、缓存一致性、写回顺序中的内核崩溃点

也就是说，阶段 5 解决的是“系统如何在被打断时保持可观测、可恢复、可诊断”，这正是后续做 ext2 工程化实现所需要的基础能力。
