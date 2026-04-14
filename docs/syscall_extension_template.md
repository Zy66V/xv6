# 系统调用扩展模板与 ext2 接口草案

## 1. 设计目的

本阶段的重点不是大量新增系统调用，而是把 xv6 中“新增一个系统调用究竟要改哪些文件、每一层各负责什么”整理成一套稳定模板。这样后续扩展 ext2 用户接口时，就不需要每次重新追代码。

本模板兼顾两个目标：

1. 满足 syscall lab 中 `trace` 的实现路径整理。
2. 为后续 ext2 的专用接口预留清晰的改造位置。

## 2. xv6 新增系统调用的完整链路

以本阶段新增的 `trace` 为例，新增一个系统调用通常需要同步修改以下层次。

### 2.1 用户态声明

文件：

- [user/user.h](/home/zy/xv6-labs-2024/user/user.h)

作用：

- 暴露用户态可调用的函数原型，例如：

```c
int trace(int);
```

### 2.2 生成用户态 stub

文件：

- [user/usys.pl](/home/zy/xv6-labs-2024/user/usys.pl)

作用：

- 通过 `entry("trace");` 生成 `usys.S`
- stub 的核心工作是：
  - 把 syscall 编号写入 `a7`
  - 执行 `ecall`
  - 返回到用户态调用者

### 2.3 分配 syscall 编号

文件：

- [kernel/syscall.h](/home/zy/xv6-labs-2024/kernel/syscall.h)

作用：

- 为新系统调用分配唯一编号，例如：

```c
#define SYS_trace 22
```

### 2.4 内核实现函数

文件：

- [kernel/sysproc.c](/home/zy/xv6-labs-2024/kernel/sysproc.c)
- 或 `kernel/sysfile.c` / `kernel/syscall.c` / 专用模块

作用：

- 编写真正的 `sys_trace()` 内核入口
- 通过 `argint`、`argaddr`、`argstr` 解析用户参数
- 调用更底层的内核逻辑，或者直接修改当前进程状态

本阶段 `sys_trace()` 的职责很简单：把 mask 写入 `myproc()->tracemask`。

### 2.5 syscall 分发

文件：

- [kernel/syscall.c](/home/zy/xv6-labs-2024/kernel/syscall.c)

需要做两件事：

1. 增加 `extern uint64 sys_trace(void);`
2. 在 `syscalls[]` 表中加入：

```c
[SYS_trace] sys_trace,
```

如果需要类似 `trace` 这样的“按名称打印”，还应同步维护 syscall 号到名称的映射表。

### 2.6 进程状态继承

文件：

- [kernel/proc.h](/home/zy/xv6-labs-2024/kernel/proc.h)
- [kernel/proc.c](/home/zy/xv6-labs-2024/kernel/proc.c)

当系统调用需要“影响进程长期状态”时，应检查是否需要放进 `struct proc`，并处理：

1. 初始值
2. `fork()` 时是否继承
3. `freeproc()` 时是否清零

本阶段：

- 新增 `p->tracemask`
- `fork()` 让子进程继承父进程的 trace mask
- `freeproc()` 在回收时清零

这一步很重要，因为很多系统调用扩展并不只是“一次调用立刻返回”，而是会改变进程后续行为。

## 3. `trace` 的执行流程

### 3.1 用户态

用户通过命令：

```bash
trace 32 grep hello README
```

来做两件事：

1. 先调用 `trace(mask)` 设置当前进程的 syscall 跟踪位图
2. 再 `exec()` 真正要运行的命令

由于 `trace` 状态保存在 `struct proc` 中，而 `exec()` 不会更换 `struct proc`，因此被执行的新程序会继承这个配置。

### 3.2 内核态

1. `sys_trace()` 写入 `p->tracemask`
2. 之后每次进入 [kernel/syscall.c](/home/zy/xv6-labs-2024/kernel/syscall.c) 的 `syscall()`
3. 如果 `p->tracemask & (1 << num)` 非零
4. 就打印：

```text
pid: syscall name -> return_value
```

这条链路直接体现了：

- 用户参数如何进入内核
- syscall 号如何分发
- `proc` 状态如何影响后续 syscall 行为

## 4. 新增系统调用时应优先修改哪些文件

建议按以下顺序修改，最不容易漏项：

1. `kernel/syscall.h`
2. `user/user.h`
3. `user/usys.pl`
4. `kernel/syscall.c`
5. 具体实现文件，如 `kernel/sysproc.c` 或 `kernel/sysfile.c`
6. 若涉及进程长期状态，再改 `kernel/proc.h` / `kernel/proc.c`
7. 若需要用户命令，再补 `user/*.c` 与 `Makefile`

## 5. ext2 未来接口草案

本阶段先只做接口设计草案，不急着全部实现。目标是让后续 ext2 接口扩展有明确落点。

### 5.1 `ext2stat`

建议原型：

```c
int ext2stat(const char *path, struct ext2stat *st);
```

用途：

- 获取 ext2 inode 的元数据
- 用于展示 inode 号、文件类型、块数、链接数等

内核主要改动点：

- `user/user.h`
- `user/usys.pl`
- `kernel/syscall.h`
- `kernel/syscall.c`
- `kernel/sysfile.c`
- `kernel/ext2*.c`

### 5.2 `readdir`

建议原型：

```c
int readdir(int fd, struct dirent *de);
```

用途：

- 面向 ext2 或通用文件接口的目录遍历
- 后续 `ls_ext2`、路径调试工具都能复用

内核主要改动点：

- 可能需要扩展 `struct file` 的目录读取语义
- 若保持 xv6 原生 FS 与 ext2 并行，则需要在 `file.c/sysfile.c` 里做类型分发

### 5.3 `prefetch`

建议原型：

```c
int prefetch(int fd, int blockno);
```

用途：

- 给 ext2 block cache 提供显式预读提示
- 便于演示“用户接口如何驱动缓存策略”

主要依赖：

- 阶段 8 的 buffer cache 钩子
- ext2 block 映射逻辑

### 5.4 `flush` / `sync`

建议原型：

```c
int flush(int fd);
int sync(void);
```

用途：

- `flush(fd)`：主动刷写某个文件相关脏块
- `sync()`：全局刷盘，适合作为答辩演示接口

主要依赖：

- 延迟写队列
- 脏块标记与写回顺序控制

## 6. 与后续 ext2 的关系

`trace` 看起来和 ext2 不直接相关，但这一步非常关键，因为 ext2 用户接口最终也必须沿着同一条 syscall 扩展链路进入内核：

1. 用户态声明
2. stub 生成
3. syscall 编号
4. 参数搬运
5. 内核分发
6. 状态继承或文件对象状态维护

把这条路径现在整理清楚，后面扩展 `ext2stat/readdir/prefetch/flush/sync` 时就可以按模板增量推进，避免在 ext2 阶段一边做文件系统逻辑、一边反复摸索 syscall 接口层。
