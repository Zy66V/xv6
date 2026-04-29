# ext2 恢复工作流说明

## 设计目的

当前 ext2 已经具备三类基础能力：

- `ext2check`
  - 做巡检与定位
- `ext2repair`
  - 修复可重建的统计型元数据
  - 并补齐目录项 `file_type`
- `ext2repairtree`
  - 修复轻量目录树元数据：`file_type`、`.`/`..`、reachable inode `nlink`
- `ext2orphfix`
  - 处理“已分配但已脱离目录树”的 orphan inode：
    - regular file 回收
    - directory 重挂到 `lost+found`
    - symlink / other non-dir inode 回收
- `ext2blkfix`
  - 处理“被 inode 引用、但 bitmap 误标 free”的 block bitmap 漏标问题
- `ext2detachbad`
  - 单独把 reachable bad non-dir inode 先摘出目录树，再交给 orphan salvage
- `ext2error`
  - 直接设置或清除 `EXT2_ERROR_FS`，控制 error gate

但如果它们彼此独立使用，操作顺序仍然偏“工程人员手动判断”。因此本阶段新增 `ext2doctor`，把这三条能力串成一个更适合演示和恢复说明的工作流。

它的目标不是完整替代 fsck 或 journal，而是提供一个“先判断，再修复；修不了就隔离”的统一入口。

## 工作流分层

`ext2doctor` 当前把 ext2 问题分成三层：

### 1. 健康状态

条件：

- `clean=yes`
- `errors=no`
- metadata count 一致
- block 引用扫描没有结构性错误

处理：

- 直接报告 healthy
- 不改动磁盘状态

### 2. 可恢复的统计型元数据问题

条件：

- `ext2scanmeta()` 显示 free count 或 `used_dirs_count` 不一致
- `ext2scanblocks()` 没有发现 duplicate / invalid / free-bitmap / unexpected zero-mode

处理：

1. 调用 `ext2repairmeta()`
2. 再次读取 superblock / metadata / block scan
3. 若恢复一致，则结束
4. 若仍不一致，则把文件系统切到 `errors=yes`

这类问题通常是：

- superblock 计数被改坏
- group descriptor 计数被改坏
- 目录数量统计被改坏

### 2.4. 可安全修复的 block bitmap 漏标

条件：

- `free_bitmap > 0`
- 不存在 duplicate block
- 不存在 invalid block
- 不存在 `zero_mode_unexpected`

处理：

1. 调用 `ext2repairblocks()`
2. 把“被引用但 bitmap 说 free”的块重新标记为 allocated
3. 调用 metadata repair 子路径，把 `s_free_blocks_count` 与 `bg_free_blocks_count` 和新 bitmap 对齐
4. 重新扫描 metadata / block / tree
5. 若 `free_bitmap=0` 且 count 恢复一致，则继续恢复工作流

这一步把 `block_bad` 里最适合自动修的一类先闭环掉，而不是一律 quarantine。

### 2.6. 可安全处理的 orphan inode

条件：

- 目录树扫描本身没有 fatal error；
- 不存在缺失 `.` / `..`、`dot/dotdot mismatch`、`nlink mismatch`；
- 只剩 orphan 问题：
  - `unreachable_files > 0`
  - 和/或 `unreachable_dirs > 0`
  - 和/或 `unreachable_other > 0`

处理：

1. `ext2doctor recover` 调用 `ext2repairorphans()`
2. 从根目录递归扫描，记录 reachable inode 集合
3. 分页扫描 inode bitmap 中所有已分配 inode
4. 对不可达 regular file：
   - `itrunc`
   - inode free
   - block bitmap / inode bitmap / free count 更新
5. 对不可达 directory：
   - 重挂到 `/lost+found/orphan-dir-<inum>`
   - 修补该目录根的 `.` / `..`
   - 再做一轮 safe tree repair，收尾 `nlink`
6. 对不可达 symlink / other non-dir inode：
   - 直接释放 inode
   - 若有外置数据块则一并回收
7. `sync_ext2` 风格刷回并重新扫描
8. 若扫描结果恢复健康，则输出 `decision=healthy`

这一步不再只处理 regular file orphan，而是把“可解释、可恢复”的 orphan directory 一并纳入自动恢复链。

### 2.7. 可安全处理的 bad non-dir orphan

条件：

- block scan 里已经出现 `duplicate` 或 `invalid`
- 目录树本身没有 fatal error、`.`/`..` 错误、`nlink mismatch`
- `unreachable_dirs == 0`
- 坏块引用可以和 unreachable non-dir inode 对上

处理：

1. `ext2doctor recover` 先调用 `ext2repairorphans()`
2. 对 unreachable regular file / symlink / other non-dir inode：
   - 不再盲目走标准 `itrunc()`
   - 只释放“唯一拥有且仍有效”的块
   - duplicate / invalid block 先跳过，不抢 owner
3. 清掉对应 inode
4. 重新扫描 block / tree / metadata
5. 若 duplicate / invalid 因坏 orphan 被摘除而消失，则直接继续后续恢复流程

这一步的意义是把“坏块问题来自坏 orphan”这种场景也纳入自动恢复，而不是一律 quarantine。

### 2.8. 可安全处理的 reachable bad non-dir inode

条件：

- `block_bad=yes`
- 目录树本身没有 fatal error、`missing .`/`..`、`dot/dotdot mismatch`、`nlink mismatch`
- 对应坏 inode 仍然能在目录树中找到路径
- inode 不是目录，且 `nlink == 1`

处理：

1. 先根据 `ext2scanblocks()` 提供的 `first_invalid_inum` / `first_duplicate_inum` 找候选 inode
2. 在目录树里反查当前路径
3. 调用 `ext2detach()` 只删目录项并递减 `nlink`
4. 把它降级成 unreachable bad non-dir orphan
5. 再复用已有 bad orphan salvage
6. 重新扫描；若坏块问题只来自这类 inode，则恢复为 healthy

这一步的意义是把“可达坏文件/坏 symlink”也纳入自动恢复，而不是要求用户手工删路径。

### 3. 结构性风险

条件：

- duplicate block
- invalid block
- bitmap 说空闲但 inode 仍在引用
- 非保留区间的 `zero_mode_unexpected`
- 目录树扫描中的 `.` / `..` 错误
- inode `nlink` 与实际目录项引用次数不一致
- 已分配但不可达 inode

处理：

- 不尝试自动修复
- 直接调用 `ext2error set`
- 把文件系统切到 `errors=yes`
- 依赖后续人工分析或更完整恢复机制

这是当前展示版 ext2 的安全边界：

- 能修“统计值”
- 能修“目录项 `file_type`”
- 能修“轻量目录树元数据”
- 能处理 orphan inode：
  - 回收 regular file
  - 重挂 directory 到 `lost+found`
  - 回收 symlink / other non-dir inode
- 不能自动修更深层的“结构关系”

### 2.5. 可控的轻量结构修复

条件：

- 目录树本身没有 fatal scan error、missing `.`/`..`、不可达 inode 等更重结构问题
- 存在以下任一可安全推导的问题：
  - 目录项 `file_type` 为 `unknown` 或与 inode 实际类型不一致
  - `.` inode 指向错误
  - `..` inode 指向错误
  - reachable inode `nlink mismatch`

处理：

1. `ext2doctor recover` 先调用 `ext2repairtree`
2. 递归遍历目录树
3. 将目录项里的 `file_type` 修正为 inode 的真实类型
4. 将 `.` / `..` 的 inode 指向修正为当前目录/父目录
5. 若 `.` / `..` 缺失，则补回目录项
6. 重建 reachable inode 的 `nlink`
7. 重新扫描整个文件系统
8. 若只剩下这一类问题，则恢复为 healthy；否则继续走 quarantine

这一步的意义是把“可安全推导”的结构信息也纳入自动恢复，不再一律把所有 tree 问题都打成 quarantine。

## 关键执行流程

`ext2doctor` 的执行顺序是：

1. 读取 `ext2sbinfo()`
2. 读取 `ext2scanmeta()`
3. 读取 `ext2scanblocks()`
4. 从根目录 `/` 递归扫描目录树，统计：
   - 目录结构错误
   - link mismatch
   - unreachable inode
5. 判断是否属于结构性风险
6. 若只是轻量 tree meta，则先调用 `ext2repairtree()`
7. 若 block 问题可归因到 reachable bad non-dir inode，则先调用 `ext2detach()`
8. 若 block 问题主要来自 bad non-dir orphan，则优先调用 `ext2repairorphans()`
9. 若 block 问题属于 `free_bitmap` 漏标，则调用 `ext2repairblocks()`
10. 若只剩“可安全处理的 orphan inode”，则再次调用 `ext2repairorphans()`
11. 若重挂了 orphan directory，再补一轮 `ext2repairtree()`
12. 若仍有纯统计型 metadata 问题，则调用 `ext2repairmeta()`
13. 若只是 `unclean` / `errors=yes`，但重新扫描结果健康，则调用 `ext2seterror(image, 1)` 把状态恢复为 `clean=yes`

因此它相当于把：

- 检查
- 修复
- 清错 / 隔离

这三步收敛到了同一个命令里。

## 用户接口

新增用户工具：

- `ext2doctor`
- `ext2repairtree`
- `ext2orphfix`
- `ext2detachbad`
- `scripts/ext2_corrupt.sh`

用法：

```sh
ext2doctor
ext2doctor check
ext2doctor recover /ext2.img
ext2doctor ack /ext2.img
ext2doctor quarantine /ext2.img
ext2repairtree /ext2.img
ext2orphfix /ext2.img
ext2blkfix /ext2.img
ext2detachbad /ext2.img /badfile

scripts/ext2_corrupt.sh metadata ext2.img
scripts/ext2_corrupt.sh filetype ext2.img
scripts/ext2_corrupt.sh orphan-file ext2.img
scripts/ext2_corrupt.sh orphan-dir ext2.img
scripts/ext2_corrupt.sh orphan-symlink ext2.img
scripts/ext2_corrupt.sh orphan-invalid-file ext2.img
scripts/ext2_corrupt.sh orphan-dup-file ext2.img
scripts/ext2_corrupt.sh reachable-invalid-file ext2.img
scripts/ext2_corrupt.sh reachable-dup-file ext2.img
scripts/ext2_corrupt.sh reachable-invalid-symlink ext2.img
scripts/ext2_corrupt.sh free-bitmap ext2.img
scripts/ext2_corrupt.sh set-error ext2.img
scripts/ext2_corrupt.sh clear-error ext2.img
```

典型输出包括：

- `healthy, no further action needed`
- `decision=healthy`
- `decision=acknowledged`
- `decision=quarantined`
- `decision=quarantined-structural`
- `repaired metadata ...`
- `repaired block_bitmap ...`
- `reclaimed orphans ...`
- `acknowledged healthy on-disk state ...`
- `quarantined filesystem due to structural block inconsistency`

此外还会打印一行目录树摘要，例如：

- `tree dirs=3 files=4 errors=0 link_mismatches=0 unreachable=0 typed=12 unknown=0 filetype_mismatches=0 reserved_role_mismatches=0 feature_mismatches=0`

以及更细一层的 tree detail：

- `tree_detail fatal=0 dot=0 dotdot=0 missing_dot=0 missing_dotdot=0`

这行用于说明：当前恢复决策不再只依赖 bitmap / block 扫描，而是把以下风险也纳入了判断：

- 目录树层面的结构一致性；
- 目录项 `file_type` 与 inode 类型的一致性；
- 保留 inode 角色是否和 feature 位匹配；
- 当前可严格判断的 feature consistency 项。

## 模式语义

### `ext2doctor check`

- 只读检查
- 不修改镜像
- 若发现任意不健康状态，返回非 0

### `ext2doctor recover`

- 默认模式
- 对 metadata 问题尝试自动修复
- 对结构性问题进入 quarantine
- 对“只有 clean/error 状态不对、但扫描健康”的情况自动 acknowledge

### `ext2doctor ack`

- 只在扫描已经健康时尝试清除 `errors=yes` / `clean=no`
- 若扫描本身不健康，则拒绝清错

### `ext2doctor quarantine`

- 直接把 superblock 切到 `ERROR_FS`
- 用于演示或手动隔离风险镜像

## 宿主机造坏脚本

为了方便答辩演示和回归测试，本阶段新增：

- `scripts/ext2_corrupt.sh`

当前支持多种模式：

- `metadata`
  - 打坏 superblock / group descriptor 的空闲计数字段
  - 用于验证 `ext2doctor recover`
- `filetype`
  - 把根目录中某个目录项的 `file_type` 改坏
  - 用于验证 `ext2repairtree` 和 `ext2doctor recover`
- `tree-meta`
  - 打坏子目录 `..` 指向并污染目录 inode `nlink`
  - 用于验证 safe tree repair
- `tree-missing`
  - 删除子目录 `.` / `..` 项并污染 `nlink`
  - 用于验证 safe tree repair
- `orphan-file`
  - 删除一个根目录 regular file 的目录项，但保留 inode/block 分配
  - 用于验证 `ext2orphfix` 和 `ext2doctor recover`
- `orphan-dir`
  - 删除一个根目录子目录的目录项，但保留 inode 和目录子树
  - 用于验证 `ext2orphfix` / `ext2doctor recover` 的 `lost+found` 重挂路径
- `orphan-symlink`
  - 创建一个根目录 symlink，再删除它的目录项
  - 用于验证 non-dir other orphan 的自动回收路径
- `orphan-invalid-file`
  - 创建一个 orphan regular file，并把它的首个 direct block 指向非法块号
  - 用于验证 bad non-dir orphan salvage
- `orphan-dup-file`
  - 创建一个 orphan regular file，并让它与活文件共享首个 direct block
  - 用于验证 duplicate bad-orphan salvage
- `free-bitmap`
  - 把一个仍被 inode 引用的数据块在 bitmap 中误标成 free
  - 用于验证 `ext2blkfix`、`ext2doctor recover` 与 `ext2repair`
- `set-error`
  - 直接把 superblock 切到 `ERROR_FS`
  - 用于验证 `ext2doctor ack`
- `clear-error`
  - 直接把 superblock 置回 `VALID_FS`
  - 用于恢复宿主侧测试样本

这个脚本的目标不是做通用 ext2 fuzz 工具，而是给当前 xv6 毕设仓库提供一个可重复、可解释的“恢复演示入口”。

## 与后续 journal / crash recovery 的关系

这一步并没有实现 journal，但已经形成了一个比较清晰的“恢复入口分层”：

1. 先判断是不是统计型可重建错误；
2. 同时检查目录树级别是否已经出现结构性异常；
3. 对 metadata count、dirent `file_type`、`.`/`..`、reachable inode `nlink` 这类可安全重建的信息自动修；
4. 对 `free-bitmap` 这类 block bitmap 漏标问题，自动补回 bit 并重同步 free count；
5. 对 orphan inode 分层处理：
   - regular file 做安全回收；
   - bad non-dir orphan 做保守摘除；
   - directory 重挂到 `/lost+found`；
   - symlink / other non-dir inode 做安全回收；
6. 不能修就进入 error gate，阻止继续写。

后续如果继续做 journal / crash recovery，可以把 `ext2doctor` 继续向前扩展：

- 优先尝试 journal replay；
- replay 之后再做 metadata scan；
- 若 replay 后仍有结构性问题，再进入 quarantine。

## 当前限制

- 目录树损坏现在会被 `ext2doctor` 识别并分层处理；其中 `file_type`、`.`/`..` 指向、缺失 `.`/`..`、reachable inode `nlink` 这类轻量问题能自动修复；
- `unreachable_files` 当前可由 `ext2orphfix` / `ext2doctor recover` 自动回收；
- `orphan-invalid-file`、`orphan-dup-file` 这类 bad non-dir orphan 当前可由 `ext2repair` / `ext2doctor recover` 保守摘除；
- `reachable-invalid-file`、`reachable-dup-file`、`reachable-invalid-symlink` 这类 reachable bad non-dir inode 当前可先摘路径，再由 `ext2repair` / `ext2doctor recover` 自动收敛；
- 对“路径可完整枚举”的坏硬链接 regular file，对应的 reachable bad inode 当前可由 `ext2repair` 做 safe tree repair + 成组摘路径 + orphan salvage；
- `unreachable_dirs` 当前可自动重挂到 `/lost+found`，再交给 safe tree repair 收尾；
- `unreachable_other` 中的 non-dir inode 当前可自动回收；
- `free_bitmap` 当前可由 `ext2blkfix` / `ext2doctor recover` / `ext2repair` 自动修复，并同步 block free count；
- `ext2doctor recover` 对 `nlink > 1` 的 reachable bad inode 目前仍偏保守；
- 仍然不能自动修复 reachable directory 上的 duplicate block / invalid block；
- 仍然不是完整 fsck；
- 仍然没有 journal / replay / crash recovery。
