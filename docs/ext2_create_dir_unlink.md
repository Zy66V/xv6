# ext2 创建、目录项写入与删除设计

## 设计目的

前一轮已经补上了 ext2 的 block allocator、截断释放和写增长链路，但 ext2 仍然缺少真正的“路径级元数据更新”能力：

- `open(..., O_CREATE)` 还不能在 `/ext2/...` 下创建新文件；
- `mkdir /ext2/...` 还不能建立新目录；
- `rm /ext2/...` 还不能删除 ext2 目录项。

这意味着虽然 ext2 已经具备“写已有文件”的能力，但还不能形成最基本的可写文件系统闭环。

因此这一轮的目标是：

1. 把 inode / block allocator 真正接到路径层；
2. 让 ext2 目录项支持插入和删除；
3. 让 xv6 原生 `open(O_CREATE)`、`mkdir`、`unlink/rm` 可以直接作用于 `/ext2/...`；
4. 继续保持 xv6 原生文件系统和 ext2 并行，不替换根文件系统。

## 关键数据结构

本轮仍然围绕 ext2 的两类核心元数据展开：

- inode
  - 普通文件 inode
  - 目录 inode
- 目录项 `struct ext2_dir_entry`
  - `inode`
  - `rec_len`
  - `name_len`
  - `file_type`

与前一轮相比，这一轮新补充的关键 helper 包括：

- `ext2_dirent_reclen()`
- `ext2_dirlink_locked()`
- `ext2_dirunlink_locked()`
- `ext2_dirempty_locked()`
- `ext2_ifree_locked()`
- `ext2_create_path()`
- `ext2_mkdir_path()`
- `ext2_unlink_path()`

其中最关键的思想是：

- 目录查找、目录项插入、目录项删除都尽量在“父目录 inode 已上锁”的前提下完成；
- 真正的数据块申请和回收仍复用上一轮已经完成的 `ext2_bmap()`、`ext2_itrunc()`、`ext2_ialloc()`。

## 执行流程

### 1. `open(..., O_CREATE)` 创建 ext2 文件

当 `sys_open()` 发现路径命中 `/ext2` 前缀后，会继续进入 `ext2_fopen()`。

这一轮中，`ext2_fopen()` 对 `O_CREATE` 的处理改成：

1. 把 `/ext2/...` 映射到镜像内部路径；
2. 打开 `/ext2.img`；
3. 若设置了 `O_CREATE`，则走 `ext2_create_path()`；
4. 若对象已存在且是普通文件，则复用现有 inode；
5. 若对象不存在，则：
   - 找到父目录；
   - 分配 inode；
   - 把新名字插入父目录目录项；
   - 返回新的 `FD_EXT2`。

因此现在可以直接使用：

```sh
echo alpha >/ext2/new.txt
cat /ext2/new.txt
```

而不必依赖 ext2 专用创建命令。

### 2. `mkdir /ext2/...`

`sys_mkdir()` 现在对 `/ext2` 路径做单独分流：

1. 打开 ext2 镜像；
2. 调用 `ext2_mkdir_path()`；
3. 执行一次 `ext2_sync()`；
4. 关闭镜像。

目录创建时的关键步骤是：

1. 分配新的目录 inode；
2. 为目录分配首个数据块；
3. 在该块中初始化：
   - `.`
   - `..`
4. 把新目录名写入父目录；
5. 更新父目录 `i_links_count`。

这里采用的是 ext2 更接近真实语义的目录计数方式：

- 新目录初始 `i_links_count = 2`
- 父目录在新增子目录后 `i_links_count++`

### 3. 目录项插入

`ext2_dirlink_locked()` 负责在父目录中插入新的目录项，策略如下：

1. 先确认同名项不存在；
2. 顺序扫描现有目录块；
3. 优先复用：
   - 目录中的空洞项；
   - 某个目录项尾部可拆分出的空闲空间；
4. 如果当前块都放不下，则在目录末尾追加一个新的目录块。

这一策略有两个好处：

- 可以复用 ext2 目录项本身的变长布局；
- 不需要在这一轮引入复杂的目录压缩逻辑。

### 4. `unlink/rm /ext2/...`

`sys_unlink()` 对 `/ext2` 路径也做了单独分流，内部走 `ext2_unlink_path()`。

删除流程是：

1. 找到父目录和目标名字；
2. 禁止删除 `.` 和 `..`；
3. 若目标是目录，则先检查是否为空目录；
4. 从父目录中删除对应目录项；
5. 若删除的是目录，则父目录 `i_links_count--`；
6. 若目标 inode 引用数归零，则：
   - `ext2_itrunc()` 回收数据块；
   - `ext2_ifree_locked()` 回收 inode bitmap。

### 5. 目录项删除

`ext2_dirunlink_locked()` 采用的是适合当前阶段的简单稳定策略：

- 如果目标前面在同一块里有前驱目录项，则把前驱项的 `rec_len` 向后合并；
- 如果目标是该块中的第一个目录项，则仅把该项 `inode` 清零并保留 `rec_len`。

这样做的好处是实现稳定、容易验证，也与 ext2 目录项“删除后保留空洞以供复用”的思路一致。

### 6. inode 回收

`ext2_ifree_locked()` 负责：

1. 清除 inode bitmap 中对应 bit；
2. 更新：
   - `bg_free_inodes_count`
   - `s_free_inodes_count`
   - 若是目录，再更新 `bg_used_dirs_count`
3. 把磁盘上的 dinode 直接清零。

这里和前一轮的 `ext2_itrunc()` 配合后，才能形成真正的“先回收数据块，再回收 inode”闭环。

## 与后续 ext2 的关系

这一轮完成后，ext2 已经从“能改已有文件”推进到“可以沿路径创建与删除对象”的阶段，后续可以继续往两条线深化：

1. 接入更完整的 namespace 语义
   - 已支持 `chdir /ext2` 与相对路径解析，后续可继续统一更多 `namei/open/stat` 语义
   - 更统一的 `namei/open/stat` 语义
2. 强化一致性和恢复
   - metadata 更新顺序
   - crash consistency
   - journal / recovery

同时，这一轮也为后面继续扩展用户接口打下了基础：

- `open(O_CREATE)` 已可复用
- `mkdir` / `rm` 已可复用
- 后续只需继续完善更复杂的目录更新和回收策略

## 当前边界

虽然创建和删除主路径已经通了，但当前仍有边界：

- `link` 已接入 `/ext2` 路径，但 `symlink` 等更复杂的名字操作仍未实现；
- 目录删除当前只支持空目录；
- 还没有实现 `rename`；
- 二级和三级间接块路径已在后续大文件阶段补齐，当前创建/删除逻辑会复用统一的 `ext2_bmap()` 与 `ext2_itrunc()`；
- 后续多块大小阶段已支持 `1KiB`、`2KiB`、`4KiB` ext2 镜像；
- 仍然没有 journal / crash recovery。

因此这一轮更准确的定位是：

- **ext2 路径级 create/mkdir/unlink 基础闭环**
- 而不是“完整 POSIX 语义 ext2 已完成”
