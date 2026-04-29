# ext2check 巡检工具说明

## 设计目的

在 ext2 增加 clean / unclean 状态标记之后，还需要一个用户态工具把这些状态直观展示出来，并做基础目录树巡检。`ext2check` 的目标不是替代真正的 `fsck.ext2`，而是提供一套适合 xv6 和毕业设计展示的轻量检查入口：

- 读取 ext2 superblock 的基本信息；
- 展示 clean / unclean / error 状态；
- 核对 superblock、group descriptor、bitmap 三层 free count 是否一致；
- 从给定根目录递归遍历目录树；
- 检查目录中的 `.` 和 `..`；
- 统计每个 inode 在目录树中被引用的次数，并与 `nlink` 比较；
- 扫描所有已分配 inode 的数据块引用，检查重复引用、非法块号、bitmap 未分配块被引用；
- 在根目录 `/` 巡检模式下，对比“已分配 inode 集合”和“从根目录可达 inode 集合”，检查不可达 inode；
- 验证路径解析和 `ext2stat()` / `ext2readdirat()` 链路。

当 `ext2check` 发现的是“可由 bitmap / inode 表重建出来的统计型元数据不一致”时，本阶段还新增了一个配套修复工具 `ext2repair`，用于把检查和修复串成闭环。它只修：

- superblock 的空闲块 / 空闲 inode 计数；
- group descriptor 的空闲块 / 空闲 inode 计数；
- group descriptor 的目录 inode 计数。

更高风险的结构性问题，例如 duplicate block、不可达 inode、目录树损坏，仍然只做检测，不自动修复。

## 关键接口

本阶段新增两个 ext2 专用系统调用。

### 1. `ext2sbinfo(image, &info)`

返回 ext2 superblock 的概要信息，包括：

- `block_size`
- `blocks_count`
- `free_blocks_count`
- `inodes_count`
- `free_inodes_count`
- `groups_count`
- `state`
- `clean`
- `had_errors`

这让用户态工具不需要自己解析磁盘布局，也能直接展示当前文件系统状态。

### 2. `ext2readdirat(image, path, ents, maxent, &off)`

相比原有的 `ext2readdir()`，这个接口增加了目录偏移参数：

- 用户态传入当前偏移 `off`
- 内核从该偏移开始继续遍历目录项
- 返回若干目录项后更新 `off`

这样就能稳定分页扫描目录，而不是只能读取目录的第一页目录项。

### 3. `ext2scanmeta(image, &info)`

返回 ext2 元数据扫描摘要，主要用于校验：

- superblock 的 `free_blocks_count` / `free_inodes_count`
- 各 group descriptor 的 `bg_free_blocks_count` / `bg_free_inodes_count`
- block bitmap / inode bitmap 实际统计出来的空闲数量

当前返回的信息包括：

- `sb_free_blocks_count`
- `sb_free_inodes_count`
- `gd_free_blocks_count`
- `gd_free_inodes_count`
- `gd_used_dirs_count`
- `actual_used_dirs_count`
- `bitmap_free_blocks_count`
- `bitmap_free_inodes_count`
- `block_group_mismatches`
- `inode_group_mismatches`
- `dir_group_mismatches`
- `first_bad_block_group`
- `first_bad_inode_group`
- `first_bad_dir_group`
- `sb_vs_gd_*_ok`
- `gd_vs_bitmap_*_ok`
- `gd_vs_actual_dirs_ok`

这使 `ext2check` 不仅能检查目录树，还能检查 allocator 元数据的自洽性。这里新增的 `used_dirs_count` 校验，会把 group descriptor 中记录的“本组目录 inode 数量”和实际扫描到的目录 inode 数量做比对；同时还会记录“第一个出错的 group 编号”，方便定位。若输出为 `-1`，表示当前没有对应类型的坏 group。

### 4. `ext2scanblocks(image, &info)`

返回 inode block 引用扫描摘要，主要用于检查：

- 已分配 inode 总数
- inode 直接块和目录/文件数据块的引用数量
- 单/双/三级间接树块的引用数量
- 同一 block 是否被多个 inode 或多个路径重复引用
- 是否引用了越界 block
- 是否引用了在 block bitmap 中仍标记为空闲的 block

当前返回的信息包括：

- `allocated_inodes`
- `referenced_data_blocks`
- `referenced_tree_blocks`
- `duplicate_block_refs`
- `invalid_block_refs`
- `free_bitmap_refs`
- `first_duplicate_block`
- `first_duplicate_prev_inum`
- `first_duplicate_inum`
- `first_invalid_block`
- `first_invalid_inum`
- `first_free_bitmap_block`
- `first_free_bitmap_inum`
- `zero_mode_inodes`

这里的目标不是重建完整 `fsck` 的所有交叉引用关系，而是先把“重复分配”和“坏块引用”这两类最适合展示的问题可观测化。
如果当前镜像健康，这些 `first_*` 字段会显示为 `-1`；一旦出现问题，`ext2check` 就可以直接指出“第一个可疑块号”以及“相关 inode 编号”。对 duplicate block 来说，还会额外给出：

- `first_duplicate_prev_inum`
  - 第一次拥有这个块的 inode
- `first_duplicate_inum`
  - 后来再次引用同一块的 inode

### 5. `ext2allocinodes(image, inums, maxent, &nextinum)`

这是一个分页接口，用于枚举 inode bitmap 中“已分配”的 inode 编号：

- 用户态传入起始 inode 编号 `nextinum`
- 内核从该位置继续扫描 inode bitmap
- 返回最多 `maxent` 个已分配 inode
- 同时把 `nextinum` 更新为下一次扫描起点

`ext2check` 用它来比较：

- 从根目录 `/` 遍历实际可达的 inode
- inode bitmap 中被标记为已分配的 inode

二者的差集就是“已分配但不可达”的 inode。

### 6. `ext2istat(image, inum, &st)`

这是一个按 inode 编号读取元数据的辅助接口，返回与 `ext2stat()` 相同的 `ext2stat` 结构，但不要求用户态先知道该 inode 的路径。

`ext2check` 用它来进一步诊断不可达 inode：

- 它是目录还是普通文件
- 它的大小
- 它记录的 `nlink`

这样“不仅知道有多少不可达 inode”，还能知道“这些不可达 inode 是什么类型”。

### 7. `ext2repairmeta(image, &info)`

这是一个“只修统计元数据”的自动修复接口，返回 `struct ext2repairinfo`，其中包含：

- 修复前后的 `ext2scaninfo` 摘要；
- 实际修了多少个 superblock / group descriptor 字段；
- 修复后额外执行的 `sync` 刷回数量；
- 修复后 superblock 是否恢复为 clean。

它的目标不是替代 fsck，而是把以下三类可重建元数据安全纠正回来：

- `free_blocks_count`
- `free_inodes_count`
- `used_dirs_count`

### 8. `ext2seterror(image, clear)`

这是一个更偏“工程控制”的接口，用于直接更新 superblock 的 `EXT2_ERROR_FS` 位：

- `clear=0`
  - 设置 `ERROR_FS`
  - 同时清除 `VALID_FS`
- `clear=1`
  - 清除 `ERROR_FS`
  - 并通过一次同步把状态恢复到 `clean`

它主要服务两个场景：

- 答辩 / 演示时，手动展示 error gate 如何阻止继续写入；
- 后续若发现更高风险的一致性问题，可以先把文件系统切到“禁止写入”状态，再做修复或人工处理。

这组 superblock 信息现在还会额外带出三组 feature bitmask：

- `feature_compat`
- `feature_incompat`
- `feature_ro_compat`

这样用户态可以直接看到当前 ext2 镜像启用了哪些兼容特性，并把保留 inode 的角色解释得更贴近实际配置。

同时，内核侧的 block/inode 扫描还会把 `mode=0` 的 inode 直接拆成两类：

- `zero_mode_reserved`
  - inode 编号落在 `first_ino` 之前，通常属于 ext2 的保留 inode 区间
- `zero_mode_unexpected`
  - inode 编号不在保留区间，但 `mode` 仍为 0，属于更可疑的异常
- `first_zero_mode_reserved_inum`
  - 第一个落在保留区间的 `mode=0` inode
- `first_zero_mode_unexpected_inum`
  - 第一个不在保留区间、却出现 `mode=0` 的 inode

这样 `blocks` 摘要里的 `zero_mode` 总数就不会显得含义不明，用户态也不需要再为这件事额外逐个 inode 发 syscall。
在用户态输出里，`ext2check` 还会额外打印一行 `zero_mode_reserved_samples`，列出前几个保留区间 `mode=0` inode 的编号和标准 ext2 语义标签，用来说明这些 inode 通常属于“保留项”而不是损坏。
此外还会打印：

- `features`
  - 直接显示 superblock 的 `compat/incompat/ro_compat` 位图
  - 并把和保留 inode 角色最相关的特性拆出来展示，如：
    - `resize_inode`
    - `journal`
    - `ext_attr`
- `feature_names compat/incompat/ro_compat`
  - 把每组位图进一步展开成人类可读的特性名列表，例如：
    - `ext_attr`
    - `resize_inode`
    - `dir_index`
    - `exclude_inode`
    - `exclude_bitmap`
    - `filetype`
    - `sparse_super`
    - `large_file`
    - `has_snapshot`
    - `replica`

- `reserved_inode_summary`
  - 汇总保留区间 inode 中：
    - 已分配数量
    - `mode=0` 数量
    - 非零 `mode`、当前真的在用的数量
    - 空闲数量
- `reserved_inode_states`
  - 按编号直接列出保留区间 inode 的状态：
    - `free`
    - `zero`
    - `live`
- `reserved_feature_roles`
  - 把保留 inode 的角色和当前 feature 位关联起来，例如：
    - `resize_inode=on/off`
    - `journal=on/off`
    - `exclude=on/off`
    - `replica=on/off`
  - 用来解释为什么某些保留 inode 处于 `live` 或 `zero` 状态
- `reserved_role_checks`
  - 对几个语义最强的保留 inode 做直接一致性判断：
    - `root`
    - `resize_inode`
    - `journal`
    - `exclude`
    - `replica`
  - 输出 `ok/mismatch`
  - 若这些角色和当前 feature / inode 状态明显不一致，`ext2check` 会返回非 0
- `feature_consistency`
  - 对当前已经能严格或半严格验证的 feature 做统一一致性判断：
    - `filetype`
    - `large_file`
    - `dir_index`
    - `ext_attr`
    - `sparse_super`
  - 输出状态包括：
    - `ok`
    - `mismatch`
    - `advisory`
    - `single_group`
  - 其中：
    - `filetype`
      - 会检查目录项里的 `file_type` 是否和 inode 类型一致
      - 也会检查 `FILETYPE` feature 位和目录项编码是否匹配
    - `large_file`
      - 若扫描到大于 2GiB 的普通文件，但 `RO_COMPAT_LARGE_FILE` 未置位，则判为 `mismatch`
    - `dir_index` / `ext_attr`
      - 当前输出为 `advisory`
    - `sparse_super`
      - 单组镜像下输出 `single_group`
  - 若出现 `mismatch`，`ext2check` 会返回非 0
- `feature_consistency_detail`
  - 打印这组检查背后的关键观测量，例如：
    - 有类型的目录项数量
    - 未知类型目录项数量
    - 目录项类型不匹配数量
    - 当前扫描到的最大普通文件大小
- `reserved_live_samples`
  - 给出前几个“非零 mode、当前在用”的保留 inode 样本，并直接附带文件类型，例如：
    - `2(root:dir)`
    - `7(resize_inode:file)`
  - 这样可以直接说明 root inode 为什么不属于 `zero_mode_reserved`，以及为什么某些保留 inode 处于 live 状态

注意：这类“全文件系统”性质的检查，只在 `root=/` 时启用。若用户传入子树路径（如 `/demo`），`ext2check` 会主动跳过：

- `nlink` 全局一致性检查
- unreachable inode 检查

## 工具行为

`ext2check` 的执行流程是：

1. 通过 `ext2sbinfo()` 读取 superblock 信息并打印；
2. 通过 `ext2scanmeta()` 统计 free count，并核对 superblock、group descriptor、bitmap；
   同时核对 group descriptor 的 `bg_used_dirs_count` 是否与实际目录 inode 数一致；
3. 通过 `ext2scanblocks()` 扫描整张 ext2 镜像中的 inode block 引用摘要；
4. 对根路径执行 `ext2stat()`，确认它是目录；
5. 分配一个按 inode 编号索引的 visited bitmap，用于避免目录环；
6. 分配 inode 级统计数组，记录：
   - 是否见过该 inode
   - 声明的 `nlink`
   - 实际扫描到的目录项引用次数
7. 递归遍历目录树：
   - 对每个目录，分页调用 `ext2readdirat()`
   - 对每个目录项调用 `ext2stat()`
   - 对每个目录项把目标 inode 的实际引用次数加一
   - 检查 `.` 的 inode 是否等于当前目录 inode
   - 检查 `..` 的 inode 是否等于父目录 inode
   - 对普通文件计数
   - 对子目录继续递归
8. 在遍历结束后，对所有出现过的 inode 比较：
   - 实际引用次数
   - inode 中记录的 `nlink`
9. 若当前检查根是 `/`，通过 `ext2allocinodes()` 枚举整张文件系统的已分配 inode，并计算不可达 inode 数量；
10. 对每个不可达 inode，再通过 `ext2istat()` 读取其类型、大小、`nlink`；
11. 输出：
   - 目录数
   - 文件数
   - 错误数
   - 元数据 free count 校验摘要
   - link mismatch 数量
   - block 引用扫描摘要
   - 第一个重复/非法/free-bitmap 异常块号
   - 对应的首个异常 inode 编号
   - duplicate block 的首个 owner 对 `(prev, current)`
   - unreachable inode 数量与类型分类
   - zero-mode inode 的保留/异常拆分
   - zero-mode 的首个 inode 编号
   - 前几个保留 zero-mode inode 的编号与标签
   - 保留 inode 的 allocated/zero/live/free 总览
   - 保留 inode 的逐编号状态表
   - 前几个 live 保留 inode 的编号与标签

## 返回值约定

`ext2check` 在以下情况下返回非 0：

- superblock 不是 clean 状态；
- superblock 标记了 error；
- superblock / group descriptor / bitmap 的 free count 不一致；
- group descriptor 的 `bg_used_dirs_count` 与实际目录 inode 数不一致；
- 某个 inode 的实际引用次数与 `nlink` 不一致；
- 出现重复 block 引用、非法 block 引用、或 free bitmap block 被 inode 引用；
- 在根目录 `/` 巡检模式下，出现“已分配但不可达”的 inode；
- 在根目录 `/` 巡检模式下，出现 `zero_mode_unexpected > 0`；
- 巡检过程中发现目录项错误、路径解析错误或循环访问。

因此它既可以用于演示，也可以作为简单的自动化 smoke checker。

## 使用方式

默认检查挂载在 `/ext2.img` 上的根目录：

```sh
ext2check
```

指定镜像和起始目录：

```sh
ext2check /ext2.img /
ext2check /ext2.img /demo
```

## 典型演示流程

### clean 状态

```sh
ext2check
```

期望现象：

- `clean=yes`
- `errors=0`

### 制造 unclean 状态

```sh
echo seed >/ext2/checkdirty.txt
ext2bench seqwrite /ext2.img /checkdirty.txt 2 1024
ext2check
```

期望现象：

- `clean=no`
- `errors=0`

### 恢复到 clean

```sh
sync_ext2
ext2check
```

期望现象：

- `clean=yes`
- `errors=0`

## 与后续工作的关系

`ext2check` 不是完整 fsck，但它为后续工程化演进提供了三个基础：

1. superblock 状态可观测；
2. 目录树遍历可分页；
3. allocator 元数据的一致性可用用户态工具直接观察；
4. inode 链接计数的一致性可以直接展示；
5. block 重复分配和坏块引用可以直接展示；
6. 已分配但不可达的 inode 不仅可计数，还可分类为文件/目录/其他；
7. 巡检工具可以作为后续 crash 测试、flush 测试、journal 测试的公共入口。

如果后续继续推进，可以扩展：

- inode 引用计数检查；
- block bitmap / inode bitmap 的更细粒度修复建议；
- orphan inode 检查；
- journal replay 结果验证。

## 当前限制

- 不是完整 fsck；
- 不会修复错误；
- 当前主要检查目录树结构、superblock 状态、free count 统计一致性、inode 链接计数一致性、block 引用冲突；
- 当前还会检查 `bg_used_dirs_count` 与实际目录 inode 数是否一致；
- 当前还会区分 zero-mode inode 中哪些是保留 inode、哪些是更可疑的异常 inode；
- `nlink` 与不可达 inode 这两类全局检查只在根目录 `/` 模式下启用；如果用户传入子树路径，相关检查会主动跳过；
- 对极大目录虽然支持分页，但整体仍是教学环境中的轻量实现。
