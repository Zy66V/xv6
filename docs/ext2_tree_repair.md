# ext2 目录项类型修复设计

## 设计目的

在当前仓库里，`ext2check` 已经能够稳定发现目录项 `file_type` 与 inode 实际类型不一致的问题。但如果恢复入口只能做到“发现后 quarantine”，那么这一类本来可以安全推导的信息仍然需要人工介入，展示效果和工程完整性都不够理想。

因此本轮新增：

- 内核侧 `ext2_repair_dirent_filetypes()`
- syscall `ext2repairtree`
- 用户态 `ext2repairtree`
- `ext2repair` 聚合修复
- `ext2doctor recover` 中的自动 tree repair 分支

目标是把“可控、可推导、风险较低”的目录树元数据修复也接入恢复链路。

需要特别区分的是：本文件讨论的是“目录树内部元数据修补”，例如 `file_type`、`.` / `..`、reachable inode `nlink`。而“目录树之外、但 inode 仍分配”的 orphan regular file 回收，则由 [docs/ext2_orphan_reclaim.md](/home/zy/xv6-labs-2024/docs/ext2_orphan_reclaim.md) 单独描述。

## 关键数据结构

本阶段新增共享结构：

- `struct ext2treefixinfo`

主要字段包括：

- `dirs_scanned`
  - 扫描过多少目录 inode
- `dirents_scanned`
  - 检查过多少目录项
- `repaired_dirent_file_types`
  - 实际修复了多少个 `file_type`
- `repaired_dot_inums`
  - 修复了多少个 `.` inode 指向
- `repaired_dotdot_inums`
  - 修复了多少个 `..` inode 指向
- `added_dot_entries`
  - 补回了多少个缺失的 `.`
- `added_dotdot_entries`
  - 补回了多少个缺失的 `..`
- `repaired_nlinks`
  - 修复了多少个 reachable inode 的 `i_links_count`
- `skipped_unknown_targets`
  - 某些目录项目标 inode 无法安全解析时的跳过计数
- `revisit_skips`
  - 为避免异常目录回环而跳过的重复访问次数
- `scan_errors`
  - 修复过程中遇到的扫描错误

同时继续复用 ext2 现有的：

- `struct ext2_inode_ref`
- `struct ext2_dir_entry`
- `struct ext2_fs`

## 执行流程

### 1. 判断是否值得修

`ext2doctor recover` 并不会对所有 tree 问题都直接尝试修复，而是先判断：

- superblock 是否启用了 `INCOMPAT_FILETYPE`
- 是否确实出现了 `filetype_mismatches` 或 `unknown_dirents`
- 是否不存在更重的 tree 问题，例如：
  - `.` / `..` 错误
  - `nlink mismatch`
  - unreachable inode
  - 保留 inode 角色不一致

只有在“这是一个孤立的、可安全修复的 filetype 问题”时，才会进入 tree repair。

### 2. 从根目录开始递归修复

内核从 ext2 根目录 inode 开始遍历：

1. 读取当前目录项
2. 根据目标 inode 的 `mode` 推导真实类型
3. 对 `.` 和 `..` 推导出应有的 inode 号
4. 若 `file_type` 不一致，则写回正确值
5. 若 `.` / `..` 的 inode 指向错误，则写回正确 inode
6. 若某个目录缺失 `.` 或 `..`，则直接补回目录项
7. 统计所有 reachable inode 的实际引用次数
8. 对普通子目录继续向下递归

对于 `.` 和 `..`，直接按目录类型处理，不再对当前目录自身重复加锁，避免自锁死。

### 3. 修复 reachable inode 的链接计数

目录树遍历完成后，内核会基于实际目录项引用次数，重建 reachable inode 的 `nlink`：

- 普通文件：目录项引用次数
- 普通目录：父目录项引用 + `.` + 子目录 `..`
- 根目录：`/.`、`/..` 与子目录 `..`

这一步不会触碰 unreachable inode，因此不会把“已经脱离目录树的 inode”误当成安全可修对象。

### 4. 重新扫描并决定后续动作

修复完成后，`ext2doctor recover` 会重新执行：

- `ext2sbinfo`
- `ext2scanmeta`
- `ext2scanblocks`
- 目录树扫描

若问题已经消失，则恢复为 healthy；若仍然有更深层结构错误，则继续进入 quarantine。

## 锁与安全性

这一轮实现里有一个重要细节：

- 遍历到子目录时，不在持有父目录锁的情况下递归下钻；
- 而是先释放当前目录锁，再进入子目录，返回后重新加锁继续扫描。

这样做的目的是避免在异常目录引用场景下出现锁顺序问题，也避免对 `.` 这样的目录项产生自锁。

## 与 ext2check / ext2doctor / ext2repair 的关系

- `ext2check`
  - 负责发现 `filetype_mismatch`
- `ext2repairtree`
  - 负责修复轻量目录树元数据问题：
    - `file_type`
    - `.` / `..` 目标 inode
    - reachable inode `nlink`
- `ext2repair`
  - 先修 metadata count，再修 safe tree meta，最后回收 orphan regular file
- `ext2doctor recover`
  - 在自动恢复路径中优先尝试 safe tree repair；若只剩 orphan inode，再进入 orphan 处理

这样恢复链路就从原来的：

- metadata 可修
- 其他结构问题一律 quarantine

推进为：

- metadata 可修
- dirent `file_type` 可修
- `.` / `..` 目标 inode 可修
- reachable inode `nlink` 可修
- file-only orphan inode 可回收
- 更重结构问题 quarantine

## 与后续 ext2 的关系

这一步对后续完整可写 ext2 有两点启发：

1. 目录项本身就是一类“可重建元数据”
   - 某些字段可以由 inode 反推，不一定都要当成不可修复的结构损坏
2. 恢复策略可以分层
   - 先修可重建字段
   - 再隔离不可安全自动修复的问题

后续如果继续扩展：

- 可以考虑把目录项长度、空洞合并等目录层细节也纳入更细粒度的 repair；
- 也可以在 journal / replay 之后，再跑一层这种“轻量结构修补”。

## 当前限制

- 自动修复目录项 `file_type`；
- 自动修复 `.` / `..` 指向错误；
- 自动补回缺失的 `.` / `..`；
- 自动修复 reachable inode 的 `nlink mismatch`；
- unreachable regular file 已转交 `ext2orphfix` / `ext2doctor recover` 做安全回收；
- unreachable directory / unreachable other inode 仍不自动修复；
- 不自动修复 duplicate block / invalid block；
- 仍然不是完整 fsck，也没有 journal / crash recovery。
