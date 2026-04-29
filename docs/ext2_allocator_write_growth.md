# ext2 块分配与写增长设计

## 设计目的

前一轮已经把 ext2 透明接到了 xv6 原生 `open/read/write/close/fstat` 路径上，但当时写路径仍有一个明显边界：

- 只能改写已经存在、已经分配好的数据块；
- 不能随着文件增长继续申请新的 ext2 block；
- `O_TRUNC` 只会把逻辑大小改成 0，不会回收原有 block。

这会直接限制后续几个能力：

1. 原生 `write()` 无法把 ext2 普通文件继续写大；
2. 后续 `create` / `mkdir` 即使接进来，也缺少最基础的分配器；
3. 目录项和 inode 的元数据更新无法建立在稳定的块生命周期之上。

因此这一轮先补上 **ext2 的块分配/释放主链路**，并顺手补齐 **inode 分配 helper**，但仍然暂不进入“按路径创建新文件/目录”的目录项修改阶段。

## 关键数据结构

主要依赖 ext2 自身已有的三层元数据：

- `struct ext2_super_block`
  - 关注 `s_free_blocks_count`
  - 关注 `s_free_inodes_count`
  - 关注 `s_blocks_per_group` / `s_inodes_per_group`
- `struct ext2_group_desc`
  - 关注 `bg_block_bitmap`
  - 关注 `bg_inode_bitmap`
  - 关注 `bg_free_blocks_count`
  - 关注 `bg_free_inodes_count`
  - 目录 inode 分配时还会更新 `bg_used_dirs_count`
- `struct ext2_dinode`
  - 关注 `i_block[]`
  - 关注 `i_size`
  - 关注 `i_blocks`

在实现上，新增了几类内部 helper：

- `ext2_balloc()` / `ext2_bfree()`
- `ext2_bmap(ip, lbn, alloc)`
- `ext2_itrunc()`
- `ext2_ialloc()`
- `ext2_write_super()` / `ext2_write_group_desc()`

其中：

- 位图块本身通过 ext2 自己的 block cache 管理；
- 超级块与 group descriptor 通过 `ext2_image_io()` 直接写回镜像；
- inode 本体仍然通过现有 dirty inode + `ext2_sync_inodes()` 路径刷回。

## 执行流程

### 1. block 分配

`ext2_balloc()` 的流程是：

1. 顺序扫描每个 block group；
2. 读取 `group descriptor`，优先跳过 `bg_free_blocks_count == 0` 的组；
3. 读取该组的 block bitmap；
4. 找到第一个空闲 bit；
5. 在 bitmap 中置位，并标记 bitmap block 为 dirty；
6. 更新：
   - `gd.bg_free_blocks_count--`
   - `fs->sb.s_free_blocks_count--`
7. 把新的数据块清零，避免旧内容泄漏；
8. 返回新的 ext2 block number。

早期实现只支持 `1KiB block`，后续多块大小阶段已改为依据 `fs->block_size` 运行时计算：

- 一个 ext2 block 可以是 `1KiB`、`2KiB` 或 `4KiB`
- `i_blocks` 以 512B 扇区计数，所以每分配一个 block，`i_blocks += block_size / 512`

### 2. block 映射

`ext2_bmap()` 统一处理：

- 直接块
- 单级间接块

当 `alloc == 0` 时，它表现为只读查询；
当 `alloc == 1` 时，它会在缺块时自动分配：

1. 若目标是直接块且当前地址为 0，则分配一个数据块；
2. 若目标是单级间接块：
   - 先保证间接块本身存在；
   - 再保证间接块中的目标数据块地址存在。

这样后续 `writei()` 不需要再手写“先看有没有块、没有就退出”的特殊逻辑，而是统一走 `ext2_bmap(ip, lbn, 1)`。

### 3. 写增长

`ext2_writei()` 现在的关键变化是：

- 写入已有块时保持原语义；
- 写到文件尾之后时，可以继续申请新的 ext2 数据块；
- 文件大小 `i_size` 会随着 `endoff` 增长；
- inode 会被标记为 dirty，等待 `sync` 或 `close` 刷回。

因此现在已经支持：

- `ext2bench seqwrite /ext2.img /rw.txt 96`
- 原生 `write()` 扩大 `/ext2/rw.txt`

### 4. 截断释放

`ext2_itrunc()` 负责回收：

- 所有直接块；
- 单级间接块引用的数据块；
- 单级间接块本身。

执行后会：

- 清空 `i_block[]` 中当前支持范围内的映射；
- 把 `i_size` 置 0；
- 把 `i_blocks` 置 0；
- 把 inode 标记为 dirty。

因此原生 `O_TRUNC` 路径不再只是“逻辑清空”，而是会真正释放 ext2 数据块。

### 5. 原生 fd 写路径里的事务问题

块分配引入后，原生 `FD_EXT2` 的 `write()` 不再只是改写缓存数据，它也可能：

- 更新 ext2 block bitmap；
- 更新 superblock / group descriptor；
- 触发宿主 xv6 文件系统中 `ext2.img` 对应 inode 的 `writei()`。

这意味着 native ext2 `write()` 已经会触碰 xv6 原生日志系统，所以必须包在 `begin_op()/end_op()` 中。否则会在执行诸如：

```sh
echo Z >/ext2/rw.txt
```

时触发 `log_write outside of trans`。

本轮已经把 `ext2_fwrite()` 包进事务，修复了这一点。

## 与后续 ext2 的关系

这一轮的价值不只是“能把文件写大”，更重要的是把后续几步真正需要的基础打牢了：

1. `create` / `mkdir` 终于有了可复用的 block / inode allocator；
2. 目录项写入可以建立在稳定的 block 生命周期之上；
3. 原生 fd 路径已经能处理“写入会触发分配”的情况；
4. 后续接入更完整的写路径时，不必再重复处理 direct / indirect block 的分配逻辑。

换句话说，这一轮解决的是“写路径从只会覆盖旧块，升级为能管理 block 生命周期”。

## 当前边界

这一轮虽然补上了分配与截断主链路，但仍有明确边界：

- inode 分配 helper 已补齐，后续阶段已通过路径级 create/mkdir/unlink 对外暴露；
- 按路径创建新文件和新目录已在后续阶段接入；
- 删除目录项与 inode 回收已在后续阶段接入；
- 后续大文件阶段已补齐二级和三级间接块；
- 后续多块大小阶段已支持 `1KiB`、`2KiB`、`4KiB` ext2 镜像；
- 没有 journal / crash recovery。

因此这一步更准确的定位是：

- **ext2 可增长写入 + 截断回收基础**
- 而不是“完整可写 ext2 元数据栈已经完成”
