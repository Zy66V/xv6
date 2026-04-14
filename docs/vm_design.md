# xv6 页表设计与 pgtbl 实验整理

## 1. 设计目的

本阶段围绕 MIT xv6 `pgtbl` 实验，把用户页表、内核页表、共享只读页和 superpage 相关能力整理清楚，并把这些能力同步回毕设主分支。目标不只是通过实验，还要为后续的 COW 和 ext2 缓冲系统打基础。

本阶段重点回答四个问题：

1. xv6 的三级页表是怎么组织的。
2. 用户地址空间建立、增长、复制、销毁分别走哪些路径。
3. `TRAMPOLINE`、`TRAPFRAME`、`USYSCALL` 三类特殊映射各自承担什么职责。
4. superpage 为什么能减少页表项和 TLB 压力，以及它会给后续 COW 与缓存设计带来什么约束。

## 2. 三级页表结构

RISC-V Sv39 使用三级页表：

- level-2：索引虚拟地址的 `30..38` 位
- level-1：索引虚拟地址的 `21..29` 位
- level-0：索引虚拟地址的 `12..20` 位
- `0..11` 位：页内偏移

在 xv6 中：

- 普通 4KB 页最终落在 level-0 叶子 PTE
- 本阶段新增的 2MB superpage 会直接落在 level-1 叶子 PTE

因此，页表遍历不能再简单假设“只有 level-0 才是叶子”，否则：

- `walkaddr()` 取物理地址时会丢失 superpage 的页内偏移
- `uvmunmap()` 和 `uvmcopy()` 会把一个 2MB 映射当成 512 个普通页误处理

## 3. 用户页表建立与销毁

### 3.1 建立过程

核心入口是 [kernel/proc.c](/home/zy/xv6-labs-2024/kernel/proc.c) 的 `proc_pagetable()`：

1. 先创建空页表 `uvmcreate()`
2. 映射 `TRAMPOLINE`
3. 映射 `TRAPFRAME`
4. 在 `LAB_PGTBL` 下额外映射 `USYSCALL`

其中：

- `TRAMPOLINE`：用户态和内核态切换时执行的汇编桥
- `TRAPFRAME`：保存用户寄存器上下文
- `USYSCALL`：一页只读共享页，给 `ugetpid()` 这类“只读、轻量、频繁”的信息访问提供免 trap 快路径

### 3.2 销毁过程

核心入口是 `proc_freepagetable()` 与 `uvmfree()`：

1. 先取消 `USYSCALL`、`TRAMPOLINE`、`TRAPFRAME` 映射
2. 再释放普通用户页
3. 最后递归释放页表页

这里要特别注意：

- `USYSCALL` 的物理页是 `struct proc` 私有资源
- 它的映射需要取消，但物理页回收仍由 `freeproc()` 负责
- 这样可以避免“映射解除”和“对象回收”混在一起导致的重复释放

## 4. `TRAPFRAME`、`TRAMPOLINE`、`USYSCALL` 的关系

三者都位于用户虚拟地址空间顶端附近，但职责完全不同：

- `TRAMPOLINE`：最高地址，负责 trap 入口与返回
- `TRAPFRAME`：紧邻 `TRAMPOLINE` 下方，保存进程 trap 上下文
- `USYSCALL`：再往下一页，给用户态只读访问

这样安排的好处是：

- 高地址特殊映射集中管理，结构清晰
- 普通用户堆栈和特殊控制页分离
- 后续如果扩展更多“用户可读、内核维护”的共享页，也有明确放置模式

## 5. `ugetpid` 与 USYSCALL 共享只读页

### 5.1 设计目的

`getpid()` 本来需要一次 trap 才能进入内核返回 pid。对于这种：

- 返回值很小
- 信息变化极少
- 访问频率高

的场景，更适合把结果放进用户只读共享页。

### 5.2 关键数据结构

在 [kernel/memlayout.h](/home/zy/xv6-labs-2024/kernel/memlayout.h) 中定义：

```c
struct usyscall {
  int pid;
};
```

在 `struct proc` 中新增：

- `struct usyscall *usyscall`

### 5.3 执行流程

1. `allocproc()` 为进程分配一页 `usyscall`
2. 内核把 `pid` 写入该页
3. `proc_pagetable()` 把它映射到 `USYSCALL`，权限为 `PTE_R | PTE_U`
4. 用户态 `ugetpid()` 直接把 `USYSCALL` 当作结构体读取

这条链路说明：并不是所有用户接口都必须通过 syscall trap；对于只读共享信息，可以通过页表映射直接暴露。

## 6. `vmprint` / `kpgtbl` 调试输出

### 6.1 设计目的

页表问题的难点在于“看不见”。本阶段增加：

- `vmprint(pagetable)`
- `pgpte(va)`
- `kpgtbl()`

目的就是把页表结构可视化，便于：

- 调试特殊映射
- 检查页表层级是否符合预期
- 观察 superpage 是否真的以 level-1 叶子形式出现

### 6.2 递归打印方式

`vmprint()` 会：

1. 先打印根页表地址
2. 再递归遍历有效 PTE
3. 对每一层输出缩进、虚拟地址前缀、PTE 值和物理地址

这样可以直接看出：

- 哪一级是非叶子页表
- 哪一级已经落成叶子映射
- 高地址的 `TRAMPOLINE/TRAPFRAME/USYSCALL` 是否正确存在

## 7. superpage 的分配、映射、复制和释放

### 7.1 设计目的

普通 4KB 页优点是灵活，但页表项多、TLB 压力大。对连续的大块用户内存，如果能直接用 2MB 映射：

- 1 个 PTE 就能覆盖 512 个普通页
- 页表层级更浅
- TLB 覆盖范围更大

### 7.2 分配路径

在 [kernel/kalloc.c](/home/zy/xv6-labs-2024/kernel/kalloc.c) 中新增：

- `superalloc()`
- `superfree()`

当前策略不是预留固定大块物理内存，而是：

1. 在普通空闲页链表中搜索连续的 512 个 4KB 页
2. 且最低物理地址需要 2MB 对齐
3. 找到后整体摘下，作为一个 superpage 返回

这么做的好处是：

- 不会长期占用物理内存
- `usertests` 中的大内存压力测试不容易因为“预留区太大”失败

### 7.3 映射路径

在 [kernel/vm.c](/home/zy/xv6-labs-2024/kernel/vm.c) 中新增 `supermappages()`：

- 只走到 level-1
- 在 level-1 直接写入叶子 PTE

`uvmalloc()` 的策略是：

1. 如果当前虚拟地址 2MB 对齐，且剩余空间至少 2MB，则优先尝试 `superalloc()`
2. 若成功，则建立 superpage 映射
3. 若失败，则退回普通 4KB 页分配

这保证了：

- `pgtbltest` 能观测到 superpage
- 普通大内存场景在找不到连续 2MB 物理段时不会整体失败

### 7.4 复制路径

`uvmcopy()` 需要同时支持：

- 普通 4KB 页复制
- 2MB superpage 复制

因此本阶段引入“带 level 信息的 walk”：

- 如果叶子出现在 level-0，则复制 4KB
- 如果叶子出现在 level-1，则复制整块 2MB，并保持子进程仍是 level-1 叶子

这一步非常关键，因为 `superpg_test` 会在 `fork()` 后检查子进程页表是否仍保持 superpage 形态。

### 7.5 释放路径

`uvmunmap()` 不再固定按 4KB 递增，而是依据叶子所在层级决定步长：

- level-0：释放 4KB
- level-1：释放 2MB

否则会出现两类严重错误：

- 同一个 superpage 被重复释放 512 次
- 释放时从 superpage 中间开始，破坏仍然有效的映射

## 8. 与后续 COW 的关系

superpage 和 COW 的关系很直接：

- COW 需要在写 fault 时判断“当前叶子到底是 4KB 还是 2MB”
- 如果以后支持 superpage COW，就不能把 fault 处理路径只写成“默认 4KB 页”
- 页表遍历函数必须保留“叶子出现在哪一层”的信息

也就是说，本阶段对 `walk()/walkaddr()/uvmunmap()/uvmcopy()` 的整理，实际上已经为后续 COW 阶段铺路。

## 9. 与 ext2 缓冲系统的关系

虽然页表和文件系统看似离得远，但思路是相通的：

- superpage 的核心是“更大粒度映射”
- ext2 预读和延迟写的核心是“更大粒度缓存和批量处理”

它们共同强调两件事：

1. 元数据和数据的层级结构必须清晰
2. 一旦引入更大粒度对象，就必须重新检查复制、释放、统计和调试输出路径

这对后续 `buffer cache + prefetch + delayed write` 的设计很有启发：不能只在主路径上加新对象，还必须把生命周期和调试工具一起补齐。
