# ext2 一致性状态标记设计说明

## 设计目的

当前 ext2 移植已经支持读写、目录操作、延迟写回和显式 `sync_ext2`，但仍没有完整 journal / crash recovery。为了让毕业设计展示时能清楚说明“当前做到哪一步、风险在哪里”，本阶段增加一个轻量级的一致性状态标记：

- 写入开始前，把 ext2 superblock 标记为 unclean；
- dirty block 与 dirty inode 全部刷回后，把 superblock 标记回 clean；
- 如果打开镜像时发现上次不是 clean 状态，内核可以在 DEBUG 模式下给出诊断；
- 默认不打印额外日志，不影响测试输出。

这不是 journal，也不能回滚崩溃前的部分写入；它的目标是提供一个最小、安全、可解释的“是否干净同步过”的状态边界。

## 关键数据结构

### superblock 的 s_state

ext2 superblock 中已有 `s_state` 字段。本阶段使用两个标准状态位：

- `EXT2_VALID_FS = 1`
- `EXT2_ERROR_FS = 2`

当前策略是：

- clean：`s_state` 带有 `EXT2_VALID_FS`
- unclean：写入开始前清除 `EXT2_VALID_FS`
- error：检测到需要人工确认或修复的一致性风险时，设置 `EXT2_ERROR_FS`

### ext2_fs 会话状态

`struct ext2_fs` 新增两个字段：

- `opened_unclean`
- `session_dirty`

`opened_unclean` 表示本次打开镜像时，superblock 已经不是 clean 状态。它用于 DEBUG 诊断，提示上一次可能没有完整 `sync_ext2`。

`session_dirty` 表示本次内核会话对镜像产生了写入。它用于决定 `sync_ext2` 是否可以把 superblock 标回 clean。

## 额外增强：error gate

为了让 `EXT2_ERROR_FS` 不只是“展示位”，本轮又补上了一个真正参与行为决策的安全阀：

- 当 superblock 带有 `EXT2_ERROR_FS` 时，ext2 写路径会被拒绝；
- 只读检查仍允许继续执行；
- 只有显式清错或修复之后，才重新允许写入。

这让当前实现具备了一个最小的“隔离风险”能力：

- 一旦我们确认镜像处于风险状态，就先封住后续写入；
- 避免在可疑状态下继续扩大损坏面；
- 再通过 `ext2repair` 或显式清错恢复到可写状态。

## 执行流程

## 1. 打开镜像

`ext2_open_image()` 读取 superblock 后会检查：

```c
opened_unclean = (s_state & EXT2_VALID_FS) == 0 || (s_state & EXT2_ERROR_FS) != 0;
```

如果开启 DEBUG，会输出“上一次 ext2 session 未 clean sync”的诊断；默认关闭，不影响测试。

## 2. 写入开始

以下路径会调用 `ext2_mark_fs_dirty()`：

- block 分配 / 释放
- inode 分配 / 释放
- 文件写入
- 文件截断
- 目录项创建
- 目录项删除

`ext2_mark_fs_dirty()` 会：

1. 设置 `session_dirty = 1`；
2. 如果 superblock 当前是 clean，则清除 `EXT2_VALID_FS`；
3. 立即把更新后的 superblock 写回 `/ext2.img`。

这样即使后续 dirty block 还在内存中，磁盘上的 superblock 也已经说明“这次会话尚未 clean sync”。

## 3. 显式同步

`ext2_sync()` 的顺序是：

1. 分批刷回 dirty data blocks；
2. 分批刷回 dirty inodes；
3. 如果本轮确实刷回过 dirty 对象，则允许把 superblock 标回 clean；
4. 写回 clean superblock。

这里有一个细节：`sync_ext2` 可能打开一个新的 `ext2_fs` 句柄，而 dirty cache/inode 是全局缓存中已有的。因此只要本次 `sync_ext2` 实际刷回了 dirty 对象，就认为这是当前内核会话的同步行为，可以把 superblock 标记回 clean。

## 4. 错误状态与修复

当前新增了两个相关入口：

- `ext2repair`
  - 若发现统计型元数据确实不一致，会先把 superblock 标成 `ERROR_FS`
  - 修复完成并重新扫描确认一致后，再清除 `ERROR_FS`
  - 随后执行一次 `ext2_sync()`，恢复为 `clean=yes`
- `ext2error set|clear`
  - 用于演示或人工隔离风险
  - `set` 会把文件系统切到 `errors=yes`
  - `clear` 会清除 `ERROR_FS`，并配合一次同步恢复到干净状态

在 `errors=yes` 时，以下写路径会被拒绝：

- 新建文件 / 目录
- 删除 / 链接
- `O_TRUNC`
- 普通文件写入

## 与 journal 的区别

这个机制只记录“是否 clean sync”，不记录操作日志。

它不能保证：

- 多个元数据更新的原子性；
- 崩溃后自动回滚；
- 崩溃后自动重放；
- 目录项、bitmap、inode 三者之间一定一致。

它能提供：

- 最小状态诊断；
- 明确的 delayed write 风险边界；
- `sync_ext2` 后的 clean 标记；
- 答辩时解释“当前不是完整 journal，但已经有一致性状态感知”。

## 与后续 ext2 的关系

后续如果继续实现 journal / crash recovery，可以沿着这个状态标记扩展：

1. 写入开始前仍然清除 clean 标志；
2. 把元数据操作写入 journal 区；
3. commit journal；
4. 回放到主数据区；
5. 最后设置 clean 标志。

当前阶段相当于 journal 之前的最小一致性框架，为后续扩展预留了 superblock 状态语义和同步边界。

## 验证方式

xv6 内部验证命令：

```sh
echo seed >/ext2/statebench.txt
ext2bench seqwrite /ext2.img /statebench.txt 4 1024
sync_ext2
sync_ext2
wc /ext2/statebench.txt
```

期望现象：

- 第一次 `sync_ext2` 会刷回 dirty block、dirty inode，并额外写回 clean superblock；
- 第二次 `sync_ext2` 应输出 `0`，说明没有重复 dirty 对象；
- 文件内容和大小仍可正常读回。

error gate 验证命令：

```sh
ext2error set
ext2check
echo blocked >/ext2/blocked.txt
ext2repair
ext2check
echo recovered >/ext2/recovered.txt
cat /ext2/recovered.txt
```

期望现象：

- `ext2error set` 后，`ext2check` 显示 `errors=yes clean=no`；
- 此时写入 `/ext2/blocked.txt` 应失败；
- `ext2repair` 会把 `errors=yes` 恢复成 `errors=no clean=yes`；
- 修复后再次写入 `/ext2/recovered.txt` 应成功。

## 当前限制

- 仍然没有完整 journal；
- 仍然没有 crash recovery；
- 如果发生掉电，superblock 可以提示 unclean / error，但不能自动重放或回滚；
- 需要后续结合 fsck 或 journal 才能进一步提高崩溃一致性。
