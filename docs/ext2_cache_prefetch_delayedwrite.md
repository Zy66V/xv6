# ext2 缓冲、预读与延迟写设计

## 设计目的

阶段 11 的目标是把阶段 10 的 ext2 只读路径推进到“可展示、可观察、可写入”的工程化状态。由于当前 ext2 仍然是以 `ext2.img` 镜像文件的形式运行在 xv6 原生文件系统之上，本阶段没有直接复用 `bio.c` 的磁盘块缓存，而是在 `kernel/ext2.c` 内实现了一层**面向 ext2 镜像块的专用缓存**。

这样做的原因是：

- `bio.c` 面向的是 xv6 根文件系统所在的原始块设备；
- 当前 ext2 访问的对象是 xv6 文件系统里的普通文件 `ext2.img`；
- 如果此时强行把 ext2 也塞进 `bio.c` 的同一套设备路径，会把主线耦合得过早、过深。

因此本阶段采取“继承阶段 8 的缓存思想，但在 ext2 模块内部单独落地”的策略。

## 当前 ext2 block cache 结构

主要数据结构位于 [kernel/ext2.c](/home/zy/xv6-labs-2024/kernel/ext2.c)：

- `struct ext2_cache_entry`
  表示一个 ext2 块缓存项，记录：
  - `image_ino`
  - `blockno`
  - `valid`
  - `dirty`
  - `prefetched`
  - `ref`
  - `lastuse`
  - `data[BSIZE]`
- `ext2bcache`
  是全局 ext2 缓存池，维护缓存项数组、时钟计数和统计信息。
- `ext2icache`
  是 ext2 inode 缓存。和阶段 10 相比，本阶段让 ref 归零的 inode 也可以保留有效内容和 dirty 状态，以支撑延迟写。

## 缓冲块状态机

当前 ext2 缓冲块的状态可概括为：

1. `invalid`
   尚未装入任何 ext2 块；
2. `clean`
   已经装入 ext2 块内容，但没有被修改；
3. `prefetched`
   通过顺序访问检测预先读入，等待后续真正命中；
4. `dirty`
   已被写路径修改，但尚未同步回 `ext2.img`；
5. `flushed`
   在 `ext2sync()` 中写回成功后重新回到 clean。

当前实现不会在没有 `sync` 的情况下自动刷回 dirty 块，这样可以更直观地展示 delayed write 的效果，也能把一致性边界明确暴露出来。

## 预读触发条件

当前预读策略是“轻量级 next-block prefetch”：

1. `ext2_readi()` 在读取数据块时记录最近一次访问的逻辑块号；
2. 如果检测到当前访问块号与上一次块号连续，认为是顺序访问；
3. 这时尝试把下一逻辑块对应的磁盘块提前装入 ext2 缓存；
4. 若下一次真正读取命中这个 `prefetched` 缓冲块，则统计为 `prefetch_hit`。

这种策略的特点是：

- 实现简单；
- 对 `cat_ext2`、`ext2bench seqread` 这类线性读场景很直观；
- 不会影响原有 xv6 文件系统路径。

## 延迟写策略

当前写路径由 `ext2write()` syscall 和 `ext2_writei()` 实现，策略如下：

1. 写入时先通过块映射找到目标 ext2 数据块；
2. 修改 ext2 cache 中对应块的数据；
3. 将该块标记为 `dirty`；
4. 若写入导致文件大小扩大，则把 inode 也标记为 `dirty`；
5. 不立刻写回 `ext2.img`；
6. 用户显式调用 `sync_ext2` 或 `ext2sync()` 时，统一刷回：
   - 先刷 dirty data blocks
   - 再刷 dirty inodes

这保证了“数据块先于 inode 大小更新落盘”，比相反顺序更稳妥。

## 当前支持的写能力

本阶段写路径的边界刻意做了收敛：

- 支持对**已有文件**进行写入；
- 支持在**已有已分配块范围内**扩展文件大小；
- 不支持新的 block 分配；
- 不支持新的 inode 分配；
- 不支持目录创建与目录项插入。

也就是说，当前更适合毕业设计展示中的“已有 ext2 文件写入、延迟写、显式同步”场景，而不是完整 ext2 分配器。

## 显式 flush/sync

本阶段新增了：

- `ext2sync(image)`
  内核接口，刷回指定 ext2 镜像的 dirty data blocks 与 dirty inodes；
- [user/sync_ext2.c](/home/zy/xv6-labs-2024/user/sync_ext2.c)
  用户态命令，默认对 `/ext2.img` 执行同步。

这样可以直接演示：

1. `write_ext2` 修改数据；
2. `ext2bench stats` 看到 dirty blocks / dirty inodes 增加；
3. `sync_ext2` 后 dirty 计数下降、writeback/sync 计数上升；
4. 重启 xv6 后，写入仍然存在。

## 统计信息

本阶段新增了 `ext2cacheinfo()` syscall，统计项包括：

- `hits`
- `misses`
- `prefetches`
- `prefetch_hits`
- `delayed_writes`
- `writebacks`
- `syncs`
- `dirty_blocks`
- `dirty_inodes`

用户态通过 [user/ext2bench.c](/home/zy/xv6-labs-2024/user/ext2bench.c) 可以直接查看这些数据，并观察：

- 顺序读时 prefetch 是否触发；
- 随机读时 miss 是否上升；
- 顺序写后 delayed write / dirty block 是否增加；
- sync 后 writeback / sync 计数是否变化。

## 当前一致性风险与处理方式

当前设计的主要一致性边界如下：

1. 在 `ext2sync()` 前，dirty 数据仅存在内存中
   处理方式：要求演示和测试中显式执行 `sync_ext2`
2. 当前已支持 block / inode 分配与回收
   处理方式：通过 `sync_ext2` 或文件关闭路径分批刷回 dirty data blocks 与 dirty inodes
3. 已增加 superblock clean / unclean 状态标记
   处理方式：写入开始前清除 clean 标志，成功 sync 后重新标记 clean
4. 还没有崩溃恢复日志
   处理方式：明确将当前实现定位为“毕业设计展示版的 ext2 过渡方案”，不是完整 journaled ext2

## 与后续工作的关系

本阶段已经把下列关键链路打通：

- ext2 读路径
- ext2 写路径（已有块范围内）
- 专用块缓存
- 顺序预读
- 延迟写
- 显式同步
- 统计观测
- clean / unclean 状态标记

后续若需要继续演进，有两条方向：

1. 继续保留 ext2 专用接口，完善 block/inode 分配与目录修改；
2. 在风险可控的前提下，把 ext2 更透明地接入现有 xv6 `open/read/write/close/fstat`。
