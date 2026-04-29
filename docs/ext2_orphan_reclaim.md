# ext2 orphan inode 处理设计

## 设计目的

在当前仓库的 ext2 可写路径里，已经能正确处理：

- 正常 unlink 后的 inode/block 释放；
- metadata count 修复；
- 轻量目录树元数据修复。

但如果镜像被外部破坏，出现“目录项已经消失、inode 仍然分配、数据块仍然占用”的 orphan inode，之前的 `ext2check` 只能发现：

- `unreachable_inodes > 0`
- `unreachable_files > 0`
- `unreachable_dirs > 0`

然后把它交给 quarantine。这样虽然安全，但仍然留下了三类本可更细粒度处理的问题：

- file orphan 的空间泄漏；
- directory orphan 的可恢复目录子树。
- symlink / other non-dir orphan 的可回收 inode。

因此本轮新增：

- 内核侧 `ext2_reclaim_orphan_files()`
- syscall `ext2repairorphans`
- 用户态 `ext2orphfix`
- `ext2doctor recover` 中的 orphan reclaim 分支
- `ext2repair` 聚合入口中的 orphan reclaim 步骤

目标是把“目录树其余部分仍健康”的 orphan inode 分层纳入可安全自动修复范围：

- regular file orphan：自动回收；
- directory orphan：重挂到 `/lost+found`，再交给 safe tree repair 做收尾。
- symlink / other non-dir orphan：自动回收。

## 关键数据结构

本阶段新增共享结构：

- `struct ext2orphanfixinfo`

主要字段包括：

- `dirs_scanned`
  - 从根目录递归扫描时访问的目录数
- `dirents_scanned`
  - 遍历过的目录项数量
- `reachable_inodes`
  - 通过目录树可达的 inode 数
- `unreachable_files_found`
  - 判定为 orphan regular file 的 inode 数
- `unreachable_dirs_found`
  - 判定为 orphan directory root 的数量
- `unreachable_other_found`
  - 判定为 orphan symlink / other non-dir inode 的数量
- `reclaimed_files`
  - 实际完成回收的文件 inode 数
- `reclaimed_other`
  - 实际完成回收的 symlink / other non-dir inode 数
- `reclaimed_bytes`
  - 被回收 regular file 的总字节数
- `reclaimed_sectors`
  - 被回收 inode 原先占用的 `i_blocks` 统计值
- `reattached_dirs`
  - 实际重挂到 `lost+found` 的目录数量
- `created_lostfound`
  - 本次修复过程中是否补建过 `lost+found`
- `repaired_root_dot`
  - 对重挂目录根的 `.` 指向修补次数
- `repaired_root_dotdot`
  - 对重挂目录根的 `..` 指向修补次数
- `added_root_dot`
  - 为重挂目录根补回 `.` 的次数
- `added_root_dotdot`
  - 为重挂目录根补回 `..` 的次数
- `skipped_dirs`
  - 不可达但属于目录的 inode 数
- `skipped_other`
  - 不可达但既不是 regular file 也不是目录的 inode 数
- `scan_errors`
  - 扫描或回收过程中的错误计数
- `sync_flushed`
  - 最终 `ext2_sync()` 刷回的 dirty 对象数

同时继续复用：

- `ext2_allocated_inodes_from()`
- `ext2_ifree_locked()`
- `struct ext2_inode_ref`
- `struct ext2_fs`

## 执行流程

### 1. 先建立 reachable inode 集合

内核从 `EXT2_ROOT_INO` 开始递归扫描目录树：

1. 访问当前目录 inode
2. 标记当前 inode 为 reachable
3. 读取目录项
4. 对 `.` / `..` 只做可达性标记，不递归自环
5. 对普通子目录继续递归
6. 对普通文件与其他 inode 只记录“被目录树引用过”

这一步的目标不是修目录，而是建立一个可信的 reachable 集合。

### 2. 再扫描所有已分配 inode

reachable 集合建立之后，内核再分页遍历 inode bitmap 中所有已分配 inode：

1. 跳过保留 inode 区间 `inum < first_ino`
2. 跳过已经 reachable 的 inode
3. 对剩余不可达 inode 进一步分类：
   - directory
   - regular file
   - other

### 3. 对 regular file、directory、other 分层处理

若不可达 inode 是 regular file，则执行：

1. 记录 `unreachable_files_found`
2. 累加 `reclaimed_bytes` / `reclaimed_sectors`
3. 为所有 block 建立全局引用计数
4. 对该 inode 的 direct/indirect/double/triple indirect 指针做保守回收：
   - 唯一拥有且 bitmap 仍为 allocated 的块，安全释放
   - duplicate block 先跳过，不抢 owner
   - invalid block 直接跳过，不访问越界
   - bitmap 已 free 的块不再重复 free
5. 调用 `ext2_ifree_locked()` 释放 inode
6. 更新 inode bitmap / free count，并把 block scan 污染源从文件系统中摘除

若不可达 inode 是目录，则执行：

1. 记录 `unreachable_dirs_found`
2. 获取或补建 `/lost+found`
3. 为该目录挑选一个稳定名字，如 `orphan-dir-13`
4. 把目录项重新链接到 `/lost+found`
5. 修补目录根自己的 `.` / `..`
6. 将整棵子树重新标记为 reachable
7. 之后由 `ext2repairtree` / `ext2doctor recover` 的下一轮 safe tree repair 修正 reachable `nlink`

若不可达 inode 是其他非目录类型，则执行：

1. 记录 `unreachable_other_found`
2. 走和 regular file 相同的保守 block 回收路径
3. 调用 `ext2_ifree_locked()`
4. 记录 `reclaimed_other`

这类 inode 当前主要对应 symlink 等 non-dir 类型。它们一旦脱离目录树，也可以安全降解为“释放 inode 与可能存在的数据块”；如果它们自己的 block 指针还带着 duplicate / invalid 问题，则按同样的保守 salvage 路径处理。

### 4. 刷回并重新进入恢复链

`ext2repairorphans()` 完成后会执行 `ext2_sync()`，并把结果回填到：

- `sync_flushed`
- `state_after`
- `clean_after`
- `had_errors_after`

`ext2doctor recover` 在回收完成后会重新做：

- `ext2sbinfo`
- `ext2scanmeta`
- `ext2scanblocks`
- 目录树扫描

若 unreachable 问题已经消失，就直接回到 `decision=healthy`。

## 为什么 orphan reclaim 必须晚于 block bitmap repair

这轮实测里还有一个重要顺序约束：

- 如果某个 orphan file 引用的数据块同时又被 bitmap 漏标成 free；
- 先做 orphan reclaim，旧版 `ext2_itrunc()` 会走到 `ext2_bfree()`；
- 此时 bitmap 仍显示该块 free，会直接触发 `panic: ext2_bfree free`。

因此当前恢复顺序被固定为：

1. safe tree repair
2. block bitmap repair
3. orphan reclaim
4. post-orphan tree repair

这样 orphan reclaim 时看到的 block bitmap 已经恢复一致，不会再因为“待回收文件本身引用了 free-bitmap 坏块”而 panic。

## 为什么只回收 regular file

这是这一轮最重要的边界控制。

regular file orphan 的自动回收之所以安全，是因为：

- 它不再被任何目录项引用；
- 不需要重建 `.` / `..`；
- 不需要保留子树结构；
- 回收操作可以降解为“释放 inode 与所有数据块”。

directory orphan 之所以不适合直接删除，而更适合“先重挂、再修补”，是因为：

- 可能挂着整个不可达子树；
- 还涉及父子目录关系；
- 还可能影响 `nlink`；
- 若强删，容易把原本还能人工救回的结构信息直接抹掉。
- 但如果只是失去父目录项，重挂到 `/lost+found` 仍然是安全且可解释的。

因此当前策略是：

- regular file orphan：自动回收
- directory orphan：重挂到 `/lost+found`
- symlink / other non-dir orphan：自动回收

## 与 ext2check / ext2repair / ext2doctor 的关系

- `ext2check`
  - 负责把 `unreachable_files / unreachable_dirs / unreachable_other` 区分出来
- `ext2orphfix`
  - 独立的 orphan 修复工具
- `ext2repair`
  - 先修 metadata，再修 safe tree meta，然后处理 orphan file / orphan dir
- `ext2doctor recover`
  - 在确认 tree 其余部分健康后，自动尝试 orphan 处理，并在重挂目录后补一轮 tree repair

这让恢复链进一步推进为：

1. metadata count 可修；
2. `file_type` / `.` / `..` / reachable `nlink` 可修；
3. file orphan 可安全回收；
4. 带 duplicate / invalid block 的 non-dir orphan 可保守摘除；
5. orphan directory subtree 可安全重挂到 `/lost+found`；
6. symlink / other non-dir orphan 可安全回收；
7. 更深层结构损坏继续 quarantine。

## 与后续完整 ext2 的关系

这一步对后续完整可写 ext2 有两点价值：

1. 明确了“自动修复边界”
   - 不是所有 unreachable inode 都该自动删除；
   - 需要按 inode 类型与剩余结构信息分层处理。
2. 为后续 fsck / journal 展示留出了自然扩展点
- journal replay 之后，可以先用这套逻辑收掉 file orphan；
- journal replay 之后，可以先用这套逻辑收掉 bad orphan non-dir inode；
- 对 directory orphan 先重挂再做目录树修补；
- 对 symlink / other non-dir orphan 直接回收；
   - 对更复杂的特殊 inode 再交给更保守的人工检查或更强恢复器。

## 当前限制

- 自动回收 unreachable regular file；
- 自动保守摘除带 duplicate / invalid block 的 unreachable non-dir inode；
- 自动将 unreachable directory root 重挂到 `/lost+found`；
- 自动回收 unreachable symlink / other non-dir inode；
- 不自动修复 reachable inode 上的 duplicate block / invalid block；
- 仍然不是完整 fsck；
- 仍然没有 journal / replay / crash recovery。
