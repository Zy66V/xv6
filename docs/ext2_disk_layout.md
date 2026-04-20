# ext2 磁盘布局与阶段 9 只读原型

## 设计目的

阶段 9 的目标不是马上替换 xv6 原生文件系统，而是在内核里并行放入一套最小 ext2 只读解析模块，先把后续真正移植 ext2 所依赖的三个基础问题拆开：

1. 如何识别 ext2 超级块与关键参数；
2. 如何从 inode table 中读取指定 inode；
3. 如何在目录数据块里遍历目录项并完成按名查找。

这样做的好处是，当前 xv6 原有 `fs.c`、`file.c`、`sysfile.c` 不需要立即改动，系统仍然使用原生 xv6 文件系统启动；但 ext2 的磁盘布局、inode、目录项和块映射逻辑已经以并行模块的形式落地，后续阶段可以继续在这个基础上补路径解析、读接口、写接口和缓存优化。

## 关键数据结构

阶段 9 新增的核心数据结构位于 [kernel/ext2.h](/home/zy/xv6-labs-2024/kernel/ext2.h)：

- `struct ext2_super_block`
  用于描述 ext2 全局布局，包括 inode 总数、块总数、每组 inode 数、每组 block 数、inode 大小等。
- `struct ext2_group_desc`
  用于定位 block bitmap、inode bitmap 和 inode table。
- `struct ext2_inode`
  是 ext2 的磁盘 inode 结构，包含类型、大小、块映射数组等信息。
- `struct ext2_dir_entry`
  是 ext2 目录项的磁盘格式，采用变长记录。
- `struct ext2_dirent_info`
  是目录遍历时在内存中使用的便捷结构，补上了 `\0` 结尾的名字，便于后续 `lookup/namei` 复用。

阶段 9 的内存侧挂载状态位于 [kernel/ext2.c](/home/zy/xv6-labs-2024/kernel/ext2.c) 的 `struct ext2_mount`：

- 缓存当前设备的超级块；
- 记录 block size、inode size、group descriptor 起始块；
- 作为后续 ext2 读路径与路径解析的公共入口。

## 执行流程

当前只读原型的关键流程如下：

1. `ext2_read_super(dev, sb)`
   先读取 1024 字节偏移处的超级块，检查魔数 `0xEF53`，并确认当前镜像使用 1KiB block。
2. `ext2_read_group_desc(dev, index, gd)`
   根据 block group 下标，从 group descriptor 表中取出对应分组描述符。
3. `ext2_iget(dev, inum, ip)`
   先计算 inode 所在的 block group，再根据 inode table 起始块与 inode 偏移量读出磁盘 inode。
4. `ext2_bmap_readonly(dev, ip, lbn)`
   把文件逻辑块号映射到磁盘块号。阶段 9 已支持直接块和单级间接块。
5. `ext2_dir_next(dev, dir, off, info)`
   按偏移顺序扫描目录数据块，把变长目录项转换为便于内核处理的内存结构。
6. `ext2_lookup(dev, dir, name, out, out_inum)`
   在目录项遍历基础上完成按名查找，为后续 `ext2_namei/ext2_nameiparent` 铺路。

## ext2 与 xv6 原生文件系统布局的关键差异

ext2 与 xv6 原生文件系统的主要差异有：

- xv6 原生文件系统使用固定布局：superblock、log、inode blocks、bitmap、data blocks；
- ext2 以 block group 组织磁盘，超级块之后是 group descriptor 表，不同组内分别维护 block bitmap、inode bitmap、inode table 和数据块；
- xv6 目录项是固定长度 `DIRSIZ`，ext2 目录项是变长格式；
- xv6 inode 块映射简单，ext2 的 inode 具备直接块、单级间接块、二级间接块、三级间接块扩展空间。

因此本阶段没有直接复用 xv6 的 `struct inode` 和 `struct dirent`，而是单独定义 ext2 版本的数据结构，避免在 ext2 还未完全接入前污染原有文件系统实现。

## 当前抽象隔离方式

阶段 9 的抽象隔离策略是：

- xv6 原生文件系统仍由 `kernel/fs.c`、`kernel/file.c`、`kernel/sysfile.c` 负责；
- ext2 逻辑全部集中在 [kernel/ext2.c](/home/zy/xv6-labs-2024/kernel/ext2.c) 与 [kernel/ext2.h](/home/zy/xv6-labs-2024/kernel/ext2.h)；
- 底层磁盘读取只复用阶段 8 已经整理过的 `bread_ext()` 包装层；
- 不改动现有 `open/read/write` 主路径，避免阶段 9 就把系统启动链路和文件系统接口耦合在一起。

这种并行模块策略有两个直接收益：

1. 阶段 9 可以只验证 ext2 磁盘布局读取本身是否正确；
2. 阶段 10/11 才决定以“专用接口”还是“透明接入现有接口”的方式把 ext2 真正接到用户态。

## 与后续 ext2 阶段的关系

阶段 9 已经为后续工作提供了明确基础：

- `ext2_iget()` 是后续 inode 生命周期管理的起点；
- `ext2_dir_next()` 和 `ext2_lookup()` 可以继续扩展为 `ext2_dir_lookup()`、`ext2_namei()`、`ext2_nameiparent()`；
- `ext2_bmap_readonly()` 之后可以扩展为支持二级间接块、写路径分配和块回收；
- 阶段 8 预留的 `bread_ext()/bwrite_ext()`、缓存统计和预读/延迟写钩子，将在阶段 11 用于 ext2 block cache、prefetch 和 delayed write。

## 当前限制

为了保证这一阶段补丁可审查、可编译、可解释，当前只读原型刻意保留了边界：

- 仅支持 1KiB block 的 ext2 镜像；
- 仅实现直接块和单级间接块读取；
- 仅提供并行内核模块，尚未接入 xv6 的 `open/read/write` 用户接口；
- 尚未实现 inode 引用计数、锁、写路径、目录创建与删除；
- 当前测试样本通过 [scripts/mkext2_sample.sh](/home/zy/xv6-labs-2024/scripts/mkext2_sample.sh) 生成，主要服务于后续阶段的稳定验证。
