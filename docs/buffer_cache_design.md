# Buffer Cache 设计说明

## 设计目的

本阶段的核心目标有两层：

- 完成 `lock` 实验要求，降低 `kernel/kalloc.c` 和 `kernel/bio.c` 的锁竞争
- 在不改变 xv6 现有文件系统语义的前提下，把 `buffer cache` 整理成更适合后续 ext2 扩展的结构

和前面阶段不同，这里不只是“把实验做过”，而是要把缓存层沉淀成毕业设计后续可以继续演化的基础设施。

## 当前 bcache 结构

原始 xv6 的 `bcache` 使用单一自旋锁保护整个缓存链表：

- 查找缓存块时拿同一把锁
- 分配/淘汰缓存块时拿同一把锁
- `bpin/bunpin` 也拿同一把锁

这种设计实现简单，但随着并发读写增加，所有路径都会挤在 `bcache.lock` 上，`lock` 实验中的 `bcachetest` 会明显放大这个问题。

本阶段改成了：

- `NBUCKET` 个哈希桶
- 每个桶一把 `bcache.bucket` 锁
- 一把全局 `bcache.evict` 锁

其中：

- 桶锁负责块查找、引用计数修改和桶内链表维护
- `evict_lock` 只在 miss 且需要回收空闲 `buf` 时参与，用来串行化“查找可回收块并重新绑定”的过程

## 缓存查找路径

### 1. 命中路径

`bread(dev, blockno)` 会进入 `bget(dev, blockno)`：

1. 先按 `blockno % NBUCKET` 定位桶
2. 只拿该桶的锁
3. 在桶内查找 `(dev, blockno)` 是否已缓存
4. 命中时增加 `refcnt`
5. 释放桶锁后再拿 `buf` 的睡眠锁

这样命中路径不再需要全局大锁，多个不同块只要落在不同桶里，就可以并行进行。

### 2. miss 路径

如果桶内没有目标块：

1. 先记录 miss 统计
2. 获取 `bcache.evict`，避免并发 miss 产生重复缓存项
3. 重新检查目标桶，防止竞争窗口中别的 CPU 已完成插入
4. 若仍未命中，则跨桶扫描 `refcnt == 0` 的空闲 `buf`
5. 找到后把该 `buf` 重新绑定到目标 `(dev, blockno)`

这个过程和原版 xv6 的“全局 LRU 链 + 单锁”不同，但语义仍保持一致：

- 同一块磁盘块在缓存中仍只保留一个 `buf`
- 只有引用计数为 0 的缓存块才允许被回收

## 缓存分配/淘汰路径

本阶段没有引入复杂的多级淘汰算法，而是保留“找到一个空闲 `buf` 就复用”的策略，只是把复用路径从单链表改成了：

- 目标桶内先看有没有可复用空闲块
- 若没有，再扫描其他桶
- 从别的桶迁移空闲 `buf` 到目标桶

这样做的好处是：

- 大幅降低单锁竞争
- 保持代码复杂度仍可控
- 对后续 ext2 缓冲层来说，已经形成了“桶内管理 + 全局回收串行化”的清晰结构

## 锁粒度

当前锁粒度分成三层：

- `bcache.bucket[i].lock`
  - 保护对应桶内的 `buf` 链表和 `refcnt`
- `bcache.evict`
  - 只保护 miss 时的全局回收/重新绑定过程
- `buf.lock`
  - 保护单个缓存块的数据访问

这和 xv6 原版相比，最大的变化是把“元数据锁”和“数据块睡眠锁”之间的职责边界拉清楚了：

- 自旋锁负责缓存元数据与引用计数
- 睡眠锁负责块内容本身

## buffer 生命周期

一个 `buf` 在当前设计中的生命周期大致如下：

1. 初始化时被放入某个哈希桶
2. `bread()` 命中时增加 `refcnt`
3. 读盘后 `valid=1`
4. 持有者用完后 `brelse()` 递减 `refcnt`
5. 当 `refcnt==0` 时，这个 `buf` 进入“可回收”状态
6. 后续 miss 可以把它重新绑定到别的 `(dev, blockno)`

这条链路已经比原版 xv6 更容易扩展为：

- 多设备缓存
- ext2 块缓存
- 统计与可观测性增强

## 为 ext2 预留的接口

本阶段按要求预留了几个不会改变现有行为的接口：

- `bread_ext(dev, blockno)`
- `bwrite_ext(buf)`
- `bcache_hit_count()`
- `bcache_miss_count()`
- `bcache_recycle_count()`
- `bcache_prefetch_hook_count()`
- `bcache_delayed_write_hook_count()`

其中：

- `bread_ext/bwrite_ext` 当前只是包装层
- `prefetch hook` 目前为空实现，只做计数
- `delayed write hook` 目前为空实现，只做计数

也就是说，本阶段还没有真正实现 ext2 的预读和延迟写，但已经把插入点准备好了，后续不用再重新拆 `bio.c` 的主路径。

## 当前统计能力

当前缓存层已经能记录：

- cache hit 次数
- cache miss 次数
- 可回收 `buf` 被复用次数
- prefetch hook 被触发次数
- delayed write hook 被触发次数

这些统计暂时主要供内核内部调试和后续实验使用，后面在 ext2 阶段可以进一步扩展为用户态可观测接口。

## 对后续 ext2 的意义

这一步和 ext2 的直接关系非常强，主要体现在三点：

1. ext2 会比 xv6 原生文件系统更依赖块缓存层
   当前 `bio.c` 的结构如果还是单一大锁，后续很难再优雅扩展
2. ext2 需要更清晰的缓存块生命周期
   当前“桶锁 + 淘汰锁 + 单 buf 睡眠锁”的分层，已经具备继续演化的基础
3. ext2 需要预读和延迟写插入点
   这一阶段虽然先保留为空钩子，但接口位置已经固定，后面可以增量接入

因此，这一阶段不是简单的“做完 lock lab”，而是在为 ext2 的 `block cache + prefetch + delayed write` 做结构上的预处理。
