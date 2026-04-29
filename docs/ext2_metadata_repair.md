# ext2 元数据自动修复说明

## 设计目的

前面的 `ext2check` 已经可以发现三类“统计型元数据不一致”：

- superblock 的空闲块 / 空闲 inode 计数不对；
- group descriptor 的 `bg_free_blocks_count` / `bg_free_inodes_count` 不对；
- group descriptor 的 `bg_used_dirs_count` 和实际目录 inode 数量不对。

这类问题有一个共同点：它们都可以从 bitmap 和 inode 表重新扫描出来，因此适合先做成“安全、可解释、可展示”的自动修复能力。

本阶段不尝试修复：

- 目录树结构损坏；
- block 重复分配；
- inode 不可达；
- journal / crash recovery。

也就是说，这一轮的目标不是做完整 `fsck.ext2`，而是先提供一个面向毕业设计展示的 `metadata repair` 子集。

## 关键数据结构

本阶段新增共享结构 `struct ext2repairinfo`：

- `before`
  - 修复前的 `ext2scaninfo` 摘要
- `after`
  - 修复后的 `ext2scaninfo` 摘要
- `repaired_superblock_fields`
  - 修复了多少个 superblock 计数字段
- `repaired_group_block_fields`
  - 修复了多少个 group 的 `bg_free_blocks_count`
- `repaired_group_inode_fields`
  - 修复了多少个 group 的 `bg_free_inodes_count`
- `repaired_group_dir_fields`
  - 修复了多少个 group 的 `bg_used_dirs_count`
- `repaired_groups`
  - 本次实际写回过的 group descriptor 数量
- `sync_flushed`
  - 修复后显式 `sync` 刷回的 dirty 对象数量
- `state_after` / `clean_after` / `had_errors_after`
  - 修复并同步后的 superblock 状态

## 执行流程

### 1. 重新扫描每个 block group 的真实计数

内核新增了一个内部辅助路径，对每个 group 统一重算：

- block bitmap 实际空闲块数
- inode bitmap 实际空闲 inode 数
- inode 表里实际目录 inode 数

这个扫描结果同时被：

- `ext2_scan_metadata()`
- `ext2_repair_metadata()`

复用，避免“检查逻辑”和“修复逻辑”出现两套不一致实现。

### 2. 只在真正发现差异时标记文件系统 dirty

若某个 group 的统计字段和重算值不一致，则：

1. 调用 `ext2_mark_fs_dirty()`，先把 superblock 标为 unclean；
2. 改写对应的 group descriptor；
3. 最后按真实总数改写 superblock 的空闲块 / 空闲 inode 统计。

如果整个扫描过程中没有发现任何可修复差异，则不会额外改动磁盘元数据。

### 3. 修复后执行一次显式 sync

`ext2repair` 在内核修复完统计值之后，会再执行一次 `ext2_sync()`：

- 保证本次修复持久化落盘；
- 若当前没有剩余 dirty 对象，则把 superblock 状态重新标回 clean。

因此它的语义是：

- 先修复可重建的统计元数据；
- 再把这次修复安全刷盘。

## 用户接口

本阶段新增 syscall：

- `ext2repairmeta(image, &info)`

新增用户工具：

- `ext2repair`

用法：

```sh
ext2repair
ext2repair /ext2.img
```

输出会同时展示：

- 修了多少字段；
- 修了多少个 group；
- 修复前后的 mismatch 摘要；
- 修复后是否恢复为 clean 状态。

## 与后续 ext2 的关系

这一步为后续工程化增强提供了两个基础：

1. 它让 `ext2check` 不再只是“发现问题”，还能和 `ext2repair` 组成“发现 -> 修复 -> 再验证”的闭环。
2. 它明确划分了“可重建统计元数据修复”和“真正的崩溃恢复”之间的边界：
   - 前者适合当前 xv6/ext2 展示版先实现；
   - 后者需要 journal、replay、写入顺序约束等更复杂机制，属于后续更高阶段。

在本阶段之后，这条链路又进一步被 `ext2doctor` 收拢成统一恢复入口：

- 先判断是不是“只坏了统计元数据”；
- 若是，则调用 `ext2repair` 自动修复；
- 若 block bitmap 只是“漏标 allocated block”，则先走 `ext2repairblocks()` 补 bit，再回到这条 metadata 重同步路径；
- 若不是，则转入 `errors=yes` 的隔离状态。

## 当前限制

- 只能修复 bitmap / inode 表可重建出来的统计字段；
- 不会修复 block 重复分配、坏块引用、不可达 inode、目录树损坏；
- 不是 journal，也不能替代 crash recovery；
- 若 `ext2check` 报的是结构性错误，仍需要人工分析或后续更完整的恢复机制。
