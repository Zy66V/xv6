# ext2 block bitmap 安全修复说明

## 设计目的

在当前 ext2 展示版里，`ext2check` 已经能发现一类很典型的 block 级错误：

- inode 仍然引用某个数据块；
- 但 block bitmap 却把这个块标成了 free；
- 进一步表现为：
  - `free_bitmap > 0`
  - `first_free_bitmap_block != -1`
  - `first_free_bitmap_inum != -1`

这类错误比 duplicate block、invalid block 更“温和”一些，因为块的唯一 owner 仍然是明确的，问题主要出在 bitmap 丢失了“已分配”标记。因此它适合被纳入“可安全自动修复”的范围。

本阶段新增：

- 内核 `ext2_repair_block_bitmap()`
- syscall `ext2repairblocks(image, &info)`
- 用户工具 `ext2blkfix`
- `ext2doctor recover` 与 `ext2repair` 中的自动 block bitmap 修复步骤

目标是把“被 inode 引用、但 bitmap 误标为空闲”的块恢复成 allocated，同时把相关 free count 重新同步。

## 关键数据结构

本阶段新增共享结构 `struct ext2blockfixinfo`：

- `referenced_data_blocks`
  - 扫描到的数据块引用数
- `referenced_tree_blocks`
  - 扫描到的间接块 / 元数据树块引用数
- `free_bitmap_refs_before`
  - 修复前有多少个“被引用但 bitmap 说 free”的块
- `duplicate_block_refs`
  - 是否存在 duplicate block
- `invalid_block_refs`
  - 是否存在非法块号
- `zero_mode_unexpected`
  - 是否存在非保留区间 `mode=0` inode
- `repaired_block_bits`
  - 本次实际补回了多少个 bitmap bit
- `first_repaired_block`
  - 第一个被补回的块号
- `resynced_superblock_fields`
  - 为了和新 bitmap 对齐，重同步了多少个 superblock 计数字段
- `resynced_group_block_fields`
  - 为了和新 bitmap 对齐，重同步了多少个 group block count 字段
- `resynced_groups`
  - 实际回写了多少个 group descriptor
- `sync_flushed`
  - 修复后 `ext2_sync()` 刷回的 dirty 对象数量
- `repairable`
  - 当前 block 问题是否属于“可安全自动修复”

## 可修复边界

`free-bitmap` 修复并不是“所有 block 结构错误都能自动修”。

当前只在以下条件同时满足时才允许自动修：

- `free_bitmap_refs_before > 0`
- `duplicate_block_refs == 0`
- `invalid_block_refs == 0`
- `zero_mode_unexpected == 0`

也就是说，当前只修：

- bitmap 漏标的 allocated block

当前不会自动修：

- duplicate block
- invalid block
- free-bitmap + duplicate 混合污染
- 需要推断 owner 归属的更复杂 block 损坏

这样做的原因是：

- 对于漏标 bitmap，引用集合本身已经足够说明“这个块应该是 allocated”；
- 但 duplicate / invalid 这类问题涉及更复杂的 owner 决策，贸然自动修容易扩大破坏面。

## 执行流程

### 1. 先重用 block 引用扫描

内核复用了 `ext2check` 同一套 block 扫描逻辑：

1. 逐个已分配 inode 扫描 direct / indirect / double indirect / triple indirect
2. 统计被引用的数据块和树块
3. 标记：
   - duplicate
   - invalid
   - free_bitmap
4. 记录第一个异常块号与 inode 号

这样“检查”和“修复”的判断依据是一致的。

### 2. 只补 bitmap bit，不直接猜 free count

真正的修复动作分两步：

1. 对每个“被引用但 bitmap 说 free”的块，把对应 bit 重新置为 allocated
2. 然后调用 `ext2_repair_metadata()` 重新扫描并重建：
   - superblock `s_free_blocks_count`
   - group descriptor `bg_free_blocks_count`

这里刻意没有在“补 bit”的同时手工增减 count，而是统一交给 metadata repair 重算。这样可以避免：

- 只修了一半，留下 `metadata count mismatch`
- 对已有 count 污染再做一次错误的增减

也就是说，本阶段的 block bitmap repair 是一条“位图修复 + 块计数重同步”的完整链路。

### 3. 为什么修复顺序要早于 orphan reclaim

这轮实测还暴露出一个关键顺序问题：

- 如果某个 orphan file 的数据块刚好也是 `free-bitmap` 坏块；
- 先做 orphan reclaim，`ext2_itrunc()` 会走到 `ext2_bfree()`；
- 这时 bitmap 仍然显示该块是 free，会直接触发 panic。

因此现在恢复顺序被明确固定为：

1. metadata repair
2. safe tree repair
3. block bitmap repair
4. orphan reclaim
5. post-orphan tree repair

这也是 `ext2doctor recover` 和 `ext2repair` 当前采用的顺序。

## 用户接口

新增 syscall：

- `ext2repairblocks(image, &info)`

新增用户工具：

- `ext2blkfix`

用法：

```sh
ext2blkfix
ext2blkfix /ext2.img
```

典型输出：

```text
ext2blkfix: image=/ext2.img referenced_data=24 referenced_tree=2 free_bitmap_before=1 repaired_block_bits=1 first_repaired_block=28 resynced_sb_fields=0 resynced_gd_block_fields=0 resynced_groups=0 duplicate=0 invalid=0 zero_mode_unexpected=0 repairable=yes sync_flushed=2 clean=yes errors=no
```

如果 bitmap bit 被补回后还需要把 count 对齐，输出里还会体现：

- `resynced_sb_fields`
- `resynced_gd_block_fields`
- `resynced_groups`

## 与后续 ext2 的关系

这一步的价值在于：

1. 让 `block_bad` 不再一律只能 quarantine
   - 至少 `free_bitmap` 这一类可以闭环修复
2. 为后续更复杂的 block-level fsck 打了基础
   - duplicate / invalid 的扫描与定位路径已经在
   - 只是暂时不做自动 owner 决策
3. 和 orphan reclaim、metadata repair 串起来之后，恢复工作流更接近一个“展示版 fsck”

## 当前限制

- 只修 `free_bitmap`，不修 duplicate / invalid
- count 重同步依赖后续 metadata repair 子路径
- 仍然没有 journal / replay / crash recovery
- 仍然不是完整 fsck
