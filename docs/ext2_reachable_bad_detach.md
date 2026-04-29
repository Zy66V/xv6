# ext2 可达坏非目录 inode 摘除说明

## 设计目的

在已有恢复链里，我们已经能自动处理：

- `free-bitmap` 漏标
- bad orphan non-dir inode

但还有一类更接近真实“在线损坏”的问题：

- inode 仍然在目录树中可达；
- inode 自身是 non-dir；
- 至少有一条路径可枚举；
- 它的 block 指针已经出现 `invalid` 或 `duplicate`。

这时直接做 block-level 修复仍然太冒险，而一律 quarantine 又太保守。所以本轮把恢复链往前推进成“两段式”：

1. 先把 reachable bad non-dir inode 从命名空间里摘掉；
2. 再复用现有 bad orphan salvage。

## 适用范围

当前支持：

- reachable regular file
- reachable symlink
- reachable other non-dir inode
- 所有路径都能枚举出的坏硬链接 regular file

前提条件：

- 当前路径可解析
- 对 `nlink > 1` 的场景，必须能把全部可达路径找齐
- block 问题来自：
  - `invalid block`
  - `duplicate block`

当前不自动处理：

- reachable directory
- 无法完整枚举全部路径的坏硬链接 inode
- 更复杂的多 owner reachability 纠缠

## 关键思路

### 1. 只摘路径，不立刻截断

新增 `ext2_detach_path()`：

- 定位父目录和目标 inode
- 删除目录项
- 递减 `i_links_count`
- 不立即 `itrunc()`
- 不立即 `ifree()`

这样坏 inode 会先从：

- reachable bad non-dir inode

降级为：

- unreachable bad non-dir orphan

### 2. 复用已有 bad orphan salvage

摘除后，后续直接进入现有 `ext2repairorphans()` 路径：

- 唯一拥有且仍有效的块安全释放
- `duplicate` / `invalid` / `free-bitmap` 异常块只跳过并记账
- 最后释放 inode

因此这里没有再发明第三套 block 修复逻辑，而是把前面已经验证过的 orphan recovery 往前接了一层。

### 3. 为什么多硬链接场景要先拿到完整路径集合

如果一个坏 inode 还有多个硬链接，那么“只删当前路径”并不能保证它真的变成 orphan。当前的保守规则是：

- 如果 `nlink == 1`，直接摘除该路径；
- 如果 `nlink > 1`，只有当恢复入口能把全部可达路径都枚举出来，才允许批量摘除。

这样可以避免：

- 只删掉一个名字，却把坏 inode 留在别的路径下；
- 把“部分可见”的 inode 错误地当成 orphan 处理。

## 工具链接入

本轮之后：

- `ext2doctor recover`
  - 会自动定位 `first_invalid_inum` / `first_duplicate_inum` 对应的 reachable path，并调用 `ext2detach`
- `ext2repair`
  - 也会在 orphan repair 前做同样的一轮 reachable bad path detach
  - 当前已经验证支持“坏硬链接 regular file 对”这类 `nlink > 1` 场景
- `ext2detachbad`
  - 可单独演示“先摘路径，再交给 orphan salvage”的中间态

## 执行流程

1. `ext2scanblocks()` 给出坏块 owner 候选 inode
2. 用户态恢复入口在 ext2 目录树中递归反查路径
3. 若 inode：
   - 可达
   - 非目录
4. 若 `nlink == 1`：
   - 直接对该路径执行 `ext2detach(image, path, &info)`
5. 若 `nlink > 1`：
   - 先枚举全部路径
   - 路径数与 `nlink` 一致时，批量执行 `ext2detach`
6. 重新扫描
7. 调用 `ext2repairorphans()`
8. 若坏块问题仅来自这些 inode，则系统回到 healthy

## 与后续 ext2 的关系

这一步说明恢复工作流已经开始具备“分阶段降级”的工程味道：

- 先隔离
- 再保守回收
- 最后重新校验

这对后续继续做：

- 更完整 block owner 决策
- 更深层目录恢复
- journal / replay

都有直接启发。

## 当前限制

- 仍不自动处理 reachable directory 的坏块问题
- `ext2doctor recover` 对 `nlink > 1` 的 reachable bad inode 目前仍偏保守；这一类当前主要由 `ext2repair` 聚合修复入口承担
- 仍没有 journal / replay / crash recovery
- 仍不是完整 fsck
