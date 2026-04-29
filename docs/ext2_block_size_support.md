# ext2 多块大小支持设计说明

## 设计目的

此前 ext2 模块只支持 `1KiB` block 的镜像，主要原因是代码中大量复用了 xv6 原生 `BSIZE=1024`：

- ext2 缓存块大小固定为 `BSIZE`
- 目录项边界按 `BSIZE` 判断
- inode table 与 group descriptor 偏移按 `BSIZE` 计算
- 文件读写时按 `BSIZE` 拆分逻辑块
- 间接块容量固定使用 `1024 / sizeof(uint)`

这会让 ext2 移植只能处理一种最小镜像格式，不利于后续展示 ext2 与 xv6 原生文件系统布局的差异。当前阶段的目标是让 ext2 模块支持：

- `1KiB` block
- `2KiB` block
- `4KiB` block

宿主 xv6 原生文件系统仍保持 `BSIZE=1024`，只在 ext2 模块内部引入可变 ext2 block size。

## 关键数据结构

### ext2_fs.block_size

`struct ext2_fs` 中的 `block_size` 成为 ext2 模块的唯一块大小来源。

挂载镜像时，内核读取 ext2 superblock：

```c
block_size = 1024 << s_log_block_size;
```

当前接受的范围是：

- `s_log_block_size = 0`，即 `1KiB`
- `s_log_block_size = 1`，即 `2KiB`
- `s_log_block_size = 2`，即 `4KiB`

超过 `4KiB` 的镜像暂不支持，因为 xv6 页大小为 `4KiB`，当前 ext2 block cache 以单页大小作为上限。

### ext2_cache_entry.data

缓存块从原来的：

```c
uchar data[BSIZE];
```

扩展为：

```c
uchar data[EXT2_MAX_BLOCK_SIZE];
```

其中 `EXT2_MAX_BLOCK_SIZE` 为 `4096`。这样一个 ext2 cache entry 可以容纳最大 `4KiB` 的 ext2 block。

同时，ext2 私有缓存 entry 数量扩展到 `128`。原因是 `4KiB` block 下每个 dirty entry 占用更多空间，顺序写和目录操作更容易积累多个脏块；扩大缓存可以减少事务内部被迫驱逐 dirty block 的概率，让 delayed write 和显式 `sync_ext2` 的边界更稳定。

### 间接块容量

单级间接块的指针数量不再固定为 `256`，而是运行时计算：

```c
nindirect = fs->block_size / sizeof(uint);
```

因此不同 block size 下的容量不同：

- `1KiB`：256 个块指针
- `2KiB`：512 个块指针
- `4KiB`：1024 个块指针

双重间接容量也随之变为：

```c
nindirect * nindirect
```

三级间接容量随之变为：

```c
nindirect * nindirect * nindirect
```

这让大文件上限随 ext2 block size 自然扩大。当前日常镜像不会大到覆盖三级间接数据块，但代码路径已经完整接入。

## 执行流程

## 1. 镜像打开与 superblock 校验

`ext2_open_image()` 的流程是：

1. 通过 xv6 原生 `namei()` 打开 `/ext2.img`；
2. 从固定偏移 `1024` 读取 ext2 superblock；
3. 校验 ext2 魔数；
4. 根据 `s_log_block_size` 推导 `fs->block_size`；
5. 计算 group descriptor 起始块；
6. 后续所有 ext2 元数据和数据访问都使用 `fs->block_size`。

这里要注意：ext2 superblock 的起始字节偏移始终是 `1024`，但 group descriptor 的位置需要按 ext2 block size 解释。

## 2. block cache 读写

`ext2_bget()` 现在使用：

```c
offset = blockno * fs->block_size;
size = fs->block_size;
```

从 `/ext2.img` 中读写完整 ext2 block。

宿主 xv6 文件系统仍然以 `1KiB` 为单位管理 `/ext2.img` 文件；当 ext2 block 为 `4KiB` 时，一次 ext2 block IO 会落到宿主文件的 4 个 xv6 block 上。

这也是为什么前一阶段需要先支持 xv6 原生双重间接：更大的 ext2 镜像和更大的写回范围都依赖宿主文件系统能承载足够大的 `/ext2.img`。

## 3. inode table 与 group descriptor 偏移

读取 inode 时，偏移改为：

```c
inode_table_block * fs->block_size + inode_index * inode_size
```

读取 group descriptor 时，偏移改为：

```c
group_desc_start * fs->block_size + index * sizeof(struct ext2_group_desc)
```

这样才能正确支持 `2KiB` 和 `4KiB` 镜像。

## 4. 目录遍历、创建与删除

目录项仍然是 ext2 的变长 `dir_entry` 格式，但目录块边界改用 `fs->block_size`：

- 遍历目录时，`off / block_size` 得到逻辑块号；
- `off % block_size` 得到块内偏移；
- `rec_len` 不能跨越当前 ext2 block 边界；
- 新建目录时，`.` 和 `..` 填满一个完整 ext2 block。

因此在 `4KiB` 镜像里，`ls /ext2` 可以看到目录大小为 `4096`，而不是原来的 `1024`。

## 5. 文件读写

`ext2_readi()` 和 `ext2_writei()` 都改为按 `fs->block_size` 拆分用户读写请求：

1. 根据文件偏移计算逻辑块号；
2. 调用 `ext2_bmap()` 找到或分配 ext2 数据块；
3. 在 ext2 block cache 中读取或修改块内对应范围；
4. 脏块由 delayed write 路径统一刷回。

对于透明接入的 `write()`，外层仍保持分段事务，避免一次用户写入导致宿主 xv6 log 事务过大。

## 与后续 ext2 的关系

多块大小支持对后续毕业设计主线有三点意义：

1. 可以更清楚地展示 ext2 与 xv6 原生文件系统布局的差异；
2. 为更大的目录块、更大的间接块容量和更大的测试镜像打基础；
3. 为后续 prefetch / delayed write 提供更真实的块大小场景。

后续如果继续优化缓存层，需要重点考虑：

- 一个 ext2 block 可能对应多个 xv6 原生 block；
- `4KiB` block 的刷回会占用更多宿主 log block；
- 预读和统计应按 ext2 block 统计，而不是按 xv6 block 统计。

## 当前限制

当前支持 `1KiB`、`2KiB`、`4KiB` ext2 block，但仍有以下限制：

- 不支持大于 `4KiB` 的 ext2 block；
- 三级间接块已实现，但受测试镜像容量限制，常规回归主要覆盖到双重间接；
- 仍未实现 journal / crash recovery；
- 默认 `make` 生成的 `ext2.img` 仍是 `1KiB` block，便于保持已有测试稳定；
- 默认非 lab 的 xv6 `FSSIZE` 已扩展到 `4000` 个 1KiB block，可容纳更大的 `ext2.img` 做展示验证。

## 验证方式

默认 `1KiB` 镜像：

```sh
./scripts/mkext2_sample.sh ext2.img
rm -f fs.img
make fs.img
make qemu CPUS=1
```

临时生成 `4KiB` 镜像：

```sh
EXT2_BLOCK_SIZE=4096 EXT2_IMAGE_KIB=1024 ./scripts/mkext2_sample.sh ext2.img
rm -f fs.img
make fs.img
make qemu CPUS=1
```

xv6 内部建议验证命令：

```sh
ls /ext2
cat /ext2/hello.txt
echo fourk >/ext2/fourk.txt
cat /ext2/fourk.txt
mkdir /ext2/fourkdir
echo nested >/ext2/fourkdir/note.txt
ls /ext2/fourkdir
ext2bench seqwrite /ext2.img /fourkbig.txt 8 4096
wc /ext2/fourkbig.txt
sync_ext2
```
