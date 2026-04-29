# ext2 inode、目录、路径解析与阶段 10 读路径

## 设计目的

阶段 9 已经完成了 ext2 超级块、group descriptor、inode 磁盘结构和目录项格式的最小只读识别。阶段 10 的目标是在此基础上继续打通真正可演示的“读路径”：

1. 建立 ext2 inode 生命周期接口；
2. 支持目录遍历和按名查找；
3. 支持路径解析；
4. 支持普通文件读取；
5. 给用户态补一组过渡命令，能直接看到 ext2 镜像里的目录和文件内容。

为了不破坏 xv6 原有启动流程，这一阶段仍然没有把 ext2 直接接进现有 `open/read/write` 主路径，而是采用“xv6 原生文件系统里保存一个 `ext2.img` 镜像文件，ext2 模块在这个镜像文件上做解析”的过渡方案。

## 关键数据结构

关键实现位于 [kernel/ext2.h](/home/zy/xv6-labs-2024/kernel/ext2.h) 与 [kernel/ext2.c](/home/zy/xv6-labs-2024/kernel/ext2.c)。

- `struct ext2_fs`
  表示一次 ext2 镜像访问上下文，记录镜像文件 inode、超级块、inode 大小、group descriptor 起始块等。
- `struct ext2_dinode`
  表示 ext2 的磁盘 inode 格式。
- `struct ext2_inode_ref`
  表示内核内的 ext2 inode 引用对象，带有 `ref`、`valid`、`lock` 和 `inum`，用于实现 `ext2_iget/ext2_iput/ext2_ilock/ext2_iunlock`。
- `struct ext2_dirent_info`
  是目录遍历时的中间结构，把 ext2 变长目录项转换成内核更容易处理的形式。
- [kernel/ext2fs.h](/home/zy/xv6-labs-2024/kernel/ext2fs.h) 中的 `struct ext2stat` 与 `struct ext2dirent`
  是阶段 10 过渡 syscall 使用的用户态可见结构。

## inode 生命周期

阶段 10 的 inode 生命周期与 xv6 原生 `iget/ilock/iput` 类似，但保持在 ext2 并行模块内部：

1. `ext2_open_image()` 打开 xv6 文件系统中的 `ext2.img`，读取超级块并建立 `ext2_fs`；
2. `ext2_iget(fs, inum)` 从 `ext2icache` 中取出或分配一个 `ext2_inode_ref`；
3. `ext2_ilock(ip)` 在首次访问时从镜像的 inode table 里把磁盘 inode 读入内存；
4. `ext2_iunlock(ip)` 释放 inode 睡眠锁；
5. `ext2_iput(ip)` 递减引用计数，为 0 时清空缓存项；
6. `ext2_close_image()` 释放底层镜像文件 inode 引用。

由于阶段 10 仍然是只读路径，因此 inode 生命周期重点是“正确读取、正确缓存、正确释放”，还不涉及 inode 更新和写回。

## 目录查找流程

目录相关能力由三层组成：

1. `ext2_dir_next()`
   按偏移顺序遍历目录数据块中的变长目录项；
2. `ext2_dir_lookup()`
   在目录项遍历基础上，根据名字找到目标 inode；
3. `ext2_readdir()`
   为用户态验证程序整理一批目录项，供 `ls_ext2` 使用。

这一阶段已经能够处理：

- 根目录遍历；
- 普通子项按名查找；
- `.` 和 `..` 这类特殊目录项；
- 目录里的普通文件和子目录。

## 路径解析流程

路径解析逻辑由 `ext2_namei()` / `ext2_nameiparent()` 完成，整体结构参考 xv6 原生 `namex()`，但明确限定在 ext2 镜像内部工作：

1. 从 ext2 根 inode `EXT2_ROOT_INO` 开始；
2. 用 `ext2skipelem()` 逐段取出路径元素；
3. 对当前目录执行 `ext2_dir_lookup()`；
4. 找到下一层 inode 后继续向下；
5. 若是 `nameiparent`，则在最后一层前停止并返回父目录 inode。

这种实现方式与 xv6 原有 `namei/nameiparent` 的关系是“结构相似、数据来源不同”：

- xv6 原生 `namei` 解析的是 xv6 文件系统里的 inode；
- ext2 `namei` 解析的是 `ext2.img` 镜像里的 inode；
- 两者当前完全并行，不共享 inode 结构，也不直接复用文件对象层。

## 文件读路径

阶段 10 的读路径是：

1. 用户态调用 `ext2read(image, path, buf, off, n)`；
2. 内核通过 `ext2_open_image()` 打开 ext2 镜像文件；
3. `ext2_namei()` 找到目标文件 inode；
4. `ext2_readi()` 根据逻辑块号调用 `ext2_bmap_readonly()`；
5. `ext2_bmap_readonly()` 支持：
   - 直接块
   - 单级间接块
6. 读取到的数据通过 `either_copyout()` 返回用户态。

因此当前已经打通了“镜像文件 -> ext2 inode -> 目录查找 -> 文件读取 -> 用户程序显示内容”的完整只读链路。

## 用户态验证程序

阶段 10 新增了两个用户程序：

- [user/ls_ext2.c](/home/zy/xv6-labs-2024/user/ls_ext2.c)
  用于列出 ext2 镜像中目录项，默认读取 `/ext2.img` 的 `/` 目录；
- [user/cat_ext2.c](/home/zy/xv6-labs-2024/user/cat_ext2.c)
  用于读取 ext2 镜像里的普通文件内容，默认读取 `/ext2.img` 中指定路径。

对应的最小过渡 syscall 为：

- `ext2stat`
- `ext2readdir`
- `ext2read`

这组接口的定位是“阶段 10 的验证接口”，目的是让 ext2 只读路径可以在 xv6 用户态中被直接演示；阶段 11 再评估是否把 ext2 更透明地接进现有 `open/read/write/close/fstat`。

## 与 xv6 现有 open/namei 的关系

当前关系分两层：

1. 外层仍然是 xv6 原生文件系统
   它负责启动系统、保存 `/ext2.img`、提供现有 shell 和用户程序运行环境。
2. 内层是 ext2 并行只读路径
   它把 `/ext2.img` 看作一份块设备镜像，在镜像内部重新做 inode、目录和路径解析。

这种双层结构有一个很重要的工程化好处：

- 阶段 10 就能演示 ext2 的真实目录与读文件能力；
- 同时不会因为 ext2 尚未写通而破坏 xv6 的现有文件系统稳定性。

## 与阶段 11 的关系

阶段 10 完成后，阶段 11 可以继续沿着这条路径推进：

- 把 ext2 专用 syscall 升级为更完整的用户接口；
- 评估是否要透明接入现有 `open/read/write`；
- 增加写路径；
- 把阶段 8 预留的 buffer cache 统计、prefetch 和 delayed write 钩子逐步接到 ext2 block cache 上。

## 当前限制

本阶段仍然保留以下限制：

- 后续多块大小阶段已支持 `1KiB`、`2KiB`、`4KiB` ext2 镜像；
- 后续大文件阶段已补齐直接块、单级间接、双重间接和三级间接路径；
- 后续写路径阶段已接入文件增长、截断、创建和删除；
- 后续透明接入阶段已接入 xv6 原生文件描述符层；
- 当前 ext2 inode cache 主要服务于只读路径演示，还未扩展到更完整的挂载与并发策略。
