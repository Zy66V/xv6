# ext2 坏块 orphan 定向清理说明

## 设计目的

在前一轮恢复链里，`ext2doctor` 和 `ext2repair` 已经能处理：

- metadata count mismatch
- `free-bitmap` block bitmap 漏标
- 轻量目录树元数据
- 正常 orphan inode

但还有一类很尴尬的边界没有跨过去：

- inode 已经不可达；
- 但它自己的 block 指针还带着更重的结构错误；
- 典型表现是：
  - `invalid block`
  - `duplicate block`

这类问题如果一律 quarantine，系统虽然安全，但恢复链就停在“看见坏 orphan 也只能隔离”。本轮把这一步往前推进成“坏块 orphan 定向清理”：

- 只要坏块引用来自不可达的非目录 inode；
- 就走保守清理路径，把 inode 从文件系统里摘掉；
- 能安全释放的唯一块尽量释放；
- 不能安全判断 owner 的块则保留，不做冒险回收。

## 适用范围

当前只处理：

- unreachable regular file
- unreachable symlink
- unreachable other non-dir inode

当前不自动处理：

- unreachable directory 且其自身 block 指针损坏
- duplicate block 的主动 owner 重分配
- invalid block 的内容级修复

因此它本质上是“坏 orphan 定向摘除”，不是完整 block-level fsck。

## 关键思路

### 1. 不再对坏 orphan 直接走 `itrunc()`

如果一个 orphan inode 的块指针已经坏了，继续走标准 `itrunc()` 会有两个风险：

- `invalid block` 可能直接越界 panic；
- `duplicate block` 可能把仍被其他 inode 使用的块错误 free 掉。

所以本轮新增的不是“更激进的 `itrunc()`”，而是一条单独的保守路径。

### 2. 先建立全局 block 引用计数

回收坏 orphan 前，内核先复用现有 block 扫描逻辑，为所有 block 建立引用计数表。

这样对于某个 bad orphan 指向的 block，就能区分：

- `refs == 1`
  - 当前 inode 是最后一个 owner
- `refs > 1`
  - 当前 inode 只是多个 owner 之一

### 3. 只释放“唯一拥有且仍有效”的块

对坏 orphan 的每个 direct / indirect / double indirect / triple indirect 指针：

- 若块号非法：
  - 记录 `skipped_invalid`
  - 不尝试 free
- 若块号有效，但 `refs > 1`：
  - 记录 `skipped_dup`
  - 不尝试 free
- 若块号有效、`refs == 1`、bitmap 仍显示 allocated：
  - 说明这是最后一个 owner 且 block 状态自洽
  - 安全 `bfree`
- 若块号有效、`refs == 1`、但 bitmap 已经是 free：
  - 记录 `skipped_free_bitmap`
  - 不额外 free

最后再把 inode 本身从 inode bitmap 中清掉并写零 dinode。

## 为什么这是安全的

这条路径的核心原则是：

- 可以确定唯一 ownership 的，才释放；
- 不能确定 ownership 的，宁可保留。

因此它的代价是可能保留少量无法自动裁决的块，但好处是：

- 不会因为 duplicate block 把活 owner 的数据块误删；
- 不会因为 invalid block 访问越界；
- 能把“坏 orphan 持续污染 block scan”的问题摘除掉。

## 统计字段

本轮扩展了 `struct ext2orphanfixinfo`，新增：

- `salvaged_bad_files`
- `salvaged_bad_other`
- `reclaimed_unique_data_blocks`
- `reclaimed_unique_tree_blocks`
- `skipped_duplicate_block_refs`
- `skipped_invalid_block_refs`
- `skipped_free_bitmap_block_refs`

这让 `ext2repair` / `ext2doctor recover` 的输出不只说“回收了多少 orphan”，还会说明：

- 是否真的处理了 bad orphan
- 放过了多少 duplicate / invalid / free-bitmap 指针
- 额外安全释放了多少唯一数据块 / 唯一树块

## 与 ext2doctor 的关系

本轮之后，`ext2doctor recover` 多了一条更激进但仍保守的分支：

- 如果 block bad 仍存在；
- 但目录树本身没有 fatal error；
- 且问题只落在 unreachable non-dir inode 上；
- 则先尝试 orphan salvage；
- 再重新做 block / tree / metadata 扫描；
- 若坏块问题因此消失，则直接回到 `decision=healthy`。

这使得：

- `orphan-invalid-file`
- `orphan-dup-file`

这两类以前只能 quarantine 的样本，现在都能自动收敛。

## 当前限制

- 仍不主动修 reachable inode 的 duplicate / invalid block
- 仍不对 bad orphan directory 做自动 block-level 修复
- 仍然没有 journal / replay / crash recovery
- 仍然不是完整 fsck
