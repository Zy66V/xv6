# ext2 测试样本

本目录保存阶段 9/10 之后使用的 ext2 样本资产。

- `payload/`：写入 ext2 镜像的宿主机侧样本文件
- `sample.ext2`：手动执行脚本时可生成的 1KiB block ext2 测试镜像
- 仓库根目录的 `ext2.img`：`make` 时自动生成，并被打包进 xv6 的 `fs.img`

生成方式：

```bash
./scripts/mkext2_sample.sh
./scripts/mkext2_sample.sh ext2.img
EXT2_BLOCK_SIZE=4096 EXT2_IMAGE_KIB=1024 ./scripts/mkext2_sample.sh ext2.img
```

当前样本设计目标：

- 魔数与超级块字段可被 `kernel/ext2.c` 识别
- 根目录包含 `hello.txt`、`demo/`、`rw.txt`、`seq.txt`
- 目录遍历时可以观察 `.`、`..`、`lost+found`、`hello.txt`、`demo`
- xv6 用户态可通过 `ls_ext2` 和 `cat_ext2` 对 `ext2.img` 做只读验证
- xv6 用户态可通过 `write_ext2`、`sync_ext2`、`ext2bench`、`ext2check`、`ext2repair`、`ext2error`、`ext2doctor` 做写入、flush、统计、一致性巡检、统计元数据修复、error gate 和恢复工作流验证
- xv6 用户态可通过 `ext2repairtree` 单独修复轻量目录树元数据：`file_type`、`.`/`..`、reachable inode `nlink`
- xv6 用户态可通过 `ext2orphfix` 单独处理 orphan inode：
  - unreachable regular file 回收
  - unreachable directory 重挂到 `lost+found`
  - unreachable symlink / other non-dir inode 回收
- xv6 用户态可通过 `ext2blkfix` 单独修复“被 inode 引用、但 bitmap 误标 free”的 block bitmap 漏标问题
- 默认样本为 `1KiB` block；可通过 `EXT2_BLOCK_SIZE=2048` 或 `EXT2_BLOCK_SIZE=4096` 临时生成更大 block size 的样本镜像

阶段性建议验证命令：

```sh
ls /ext2
ext2bench seqwrite /ext2.img /rw.txt 96
sync_ext2
ls /ext2
echo Z >/ext2/rw.txt
ls /ext2
cat /ext2/rw.txt
```

期望现象：

- `rw.txt` 可以从初始大小增长到更大的长度，说明新的 ext2 block 可以被分配；
- `echo Z >/ext2/rw.txt` 之后，`rw.txt` 大小应变为 `2`，说明 `O_TRUNC` 路径已接入真正的截断逻辑；
- 重启 xv6 后再次 `ls /ext2`、`cat /ext2/rw.txt`，应仍能看到最新结果。

创建与删除验证命令：

```sh
echo alpha >/ext2/new.txt
cat /ext2/new.txt
mkdir /ext2/newdir
echo beta >/ext2/newdir/note.txt
ln /ext2/new.txt /ext2/new.link
cat /ext2/new.link
ls /ext2
ls /ext2/newdir
rm /ext2/new.link
rm /ext2/new.txt
rm /ext2/newdir/note.txt
rm /ext2/newdir
ls /ext2
```

`chdir /ext2` 与相对路径验证命令：

```sh
cd /ext2
ls
echo beta > rel.txt
cat rel.txt
mkdir sub
cd sub
echo gamma > inner.txt
ln inner.txt link.txt
cat link.txt
cd /
cat /ext2/sub/link.txt
```

期望现象：

- `cd /ext2` 之后，未带 `/ext2` 前缀的相对路径会落到 ext2 当前目录；
- `ls`、`cat rel.txt`、`mkdir sub`、`ln inner.txt link.txt` 都应成功；
- 在 ext2 根目录执行 `cd ..` 时，应能返回宿主 `/`，而不是被固定在 ext2 根内；
- 回到 `/` 后仍可通过绝对路径读出 `/ext2/sub/link.txt`。

ext2 程序执行验证命令：

```sh
cat /echo > /ext2/echox
/ext2/echox hello
cd /ext2
./echox world
```

期望现象：

- 复制后的 `/ext2/echox` 可以作为 ELF 程序被 `exec` 正常装载；
- 绝对路径执行 `/ext2/echox hello` 应输出 `hello`；
- 进入 ext2 当前目录后，`./echox world` 应输出 `world`；
- 裸命令名如 `echo` 仍走 xv6 原生用户程序查找，不会被 ext2 当前目录遮蔽。

持久化验证命令：

```sh
echo persist >/ext2/keep.txt
mkdir /ext2/keepdir
echo inner >/ext2/keepdir/info.txt
```

重启 xv6 后：

```sh
ls /ext2
cat /ext2/keep.txt
ls /ext2/keepdir
cat /ext2/keepdir/info.txt
```

大文件与双重间接验证命令：

```sh
echo seed >/ext2/huge.txt
ext2bench seqwrite /ext2.img /huge.txt 70 4096
wc /ext2/huge.txt
sync_ext2
wc /ext2/huge.txt
ext2bench randread /ext2.img /huge.txt 16
```

期望现象：

- `wc /ext2/huge.txt` 显示大小为 `286720`，已经超过“12 个直接块 + 1 个单级间接块”的容量上限；
- `sync_ext2` 不应再触发 `too big a transaction`；
- `randread` 能返回非零字节数，说明大文件读路径可正常回读。

多块大小验证命令：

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
```

若使用 `EXT2_BLOCK_SIZE=4096` 生成镜像，`ls /ext2` 中目录大小应显示为 `4096`。

一致性状态标记验证命令：

```sh
echo seed >/ext2/statebench.txt
ext2bench seqwrite /ext2.img /statebench.txt 4 1024
sync_ext2
sync_ext2
wc /ext2/statebench.txt
```

期望现象：

- 第一次 `sync_ext2` 会刷回 dirty 对象，并额外写回 clean superblock；
- 第二次 `sync_ext2` 应显示 `0`，说明没有重复 dirty 对象；
- 该机制只是 clean / unclean 状态标记，不是完整 journal。

ext2check 巡检验证命令：

```sh
ext2check
echo seed >/ext2/checkdirty.txt
ext2bench seqwrite /ext2.img /checkdirty.txt 2 1024
ext2check
sync_ext2
ext2check
```

期望现象：

- 初始 `ext2check` 显示 `clean=yes`
- 初始 `ext2check` 的 `metadata` 行里 `sb/gd/bitmap` 统计应一致
- 初始 `ext2check` 的 `metadata` 行里 `gd_dirs` 和 `actual_dirs` 也应一致
- 初始 `ext2check` 的 `first_*_bad` 应为 `-1`
- 初始 `ext2check` 的 `link_mismatches` 应为 `0`
- 初始 `ext2check` 的 `blocks` 行里 `dup/invalid/free_bitmap` 应为 `0`
- 初始 `ext2check` 的 `block_firsts` 行里 `dup/invalid/free_bitmap` 应为 `-1`
- 初始 `ext2check` 的 `block_first_inums` 行里 `dup/invalid/free_bitmap` 应为 `-1`
- 初始 `ext2check` 的 `block_dup_pair` 行里 `prev/current` 应为 `-1`
- 初始 `ext2check` 的 `unreachable_inodes` 应为 `0`，且 `files/dirs/other` 也应为 `0`
- 初始 `ext2check` 的 `zero_mode_reserved` 可为非 0，但 `zero_mode_unexpected` 应为 `0`
- 初始 `ext2check` 的 `zero_mode_firsts` 行里 `unexpected` 应为 `-1`
- 初始 `ext2check` 的 `features` 行应打印 `compat/incompat/ro_compat`
- 初始 `ext2check` 的 `feature_names` 三行应能把当前启用位图展开成特性名
- 初始 `ext2check` 的 `reserved_inode_summary` 行应能解释保留区间 inode 的 allocated/zero/live/free 分布
- 初始 `ext2check` 的 `reserved_feature_roles` 行应能解释 `resize_inode/journal/exclude/replica` 的 on/off 状态
- 初始 `ext2check` 的 `reserved_role_checks` 行应为 `root=ok resize_inode=ok journal=ok exclude=ok replica=ok`
- 初始 `ext2check` 的 `feature_consistency` 行应至少满足 `filetype=ok large_file=ok`
- 初始 `ext2check` 的 `feature_consistency_detail` 行应打印 typed/unknown/mismatch/max_regular 统计
- 初始 `ext2check` 的 `reserved_inode_states` 行应能逐个显示保留 inode 的 `live/zero/free`
- 初始 `ext2check` 的 `zero_mode_reserved_samples` 行应给出若干保留 inode 编号与标签
- 初始 `ext2check` 的 `reserved_live_samples` 行应至少包含 `2(root:dir)`
- 未 sync 时 `ext2check` 显示 `clean=no`
- `sync_ext2` 之后再次 `ext2check` 恢复为 `clean=yes`

ext2repair 元数据修复验证建议：

1. 在宿主机上故意构造一个“只破坏统计计数、不破坏目录树”的样本，例如把 `ext2.img` 的 superblock/group descriptor 中空闲计数字段改坏，然后重新 `make fs.img`；
2. 进入 xv6 后先执行：

```sh
ext2check
```

3. 确认 `metadata` 行出现 count mismatch 之后，执行：

```sh
ext2repair
ext2check
```

期望现象：

- `ext2repair` 会打印修复前后的 mismatch 摘要；
- 若问题仅限于统计型元数据，修复后 `ext2check` 的 `metadata` 行应恢复一致；
- 修复完成后应显示 `clean=yes`；
- 若 `ext2check` 报的是复杂 reachable directory 结构错误、`nlink > 1` 的坏 inode，或更深层 block owner 冲突，这类问题仍不应指望 `ext2repair` 自动解决；
- 但对 reachable non-dir 且 `nlink == 1` 的 duplicate / invalid block，`ext2repair` 现在会先摘路径再走 orphan salvage。

orphan inode 处理验证建议：

1. 在宿主机上执行：

```sh
scripts/ext2_corrupt.sh orphan-file ext2.img
rm -f fs.img
make fs.img
```

2. 进入 xv6 后先执行：

```sh
ext2check
```

期望现象：

- `ext2check` 会打印：
  - `unreachable allocated inode ... type=file`
  - `unreachable_inodes=1 files=1 dirs=0 other=0`
- metadata / block scan 仍应保持健康，不应出现 `dup/invalid/free_bitmap` 错误。

3. 单独回收入口：

```sh
ext2orphfix
ext2check
```

期望现象：

- `ext2orphfix` 会打印：
  - `unreachable_files=1`
  - `reclaimed_files=1`
  - `reclaimed_bytes=...`
- 再次 `ext2check` 后：
  - `unreachable_inodes=0`
  - `free_blocks` / `free_inodes` 回升
  - `clean=yes errors=no`

4. 自动恢复入口：

```sh
ext2doctor recover
ext2check
```

期望现象：

- `ext2doctor recover` 会先报告 `tree_bad=yes` 且 `unreachable=1`；
- 随后打印 `repaired orphans ... reclaimed_files=1`；
- 最终重新扫描并输出 `decision=healthy`；
- 再次 `ext2check` 后 `unreachable_inodes=0`。

orphan directory 重挂验证建议：

1. 在宿主机上执行：

```sh
scripts/ext2_corrupt.sh orphan-dir ext2.img
rm -f fs.img
make fs.img
```

2. 进入 xv6 后执行：

```sh
ext2doctor recover
ext2check
ls /ext2/lost+found
```

期望现象：

- 初始 `ext2check` 会看到：
  - `unreachable_inodes=... dirs=1`
  - 通常还会伴随根目录 `link_mismatches=1`
- `ext2doctor recover` 会打印：
  - `repaired orphans ... unreachable_dirs=1 reattached_dirs=1`
  - `post-orphan tree repair ... nlinks=1`
- 再次 `ext2check` 后：
  - `unreachable_inodes=0`
  - `link_mismatches=0`
- `ls /ext2/lost+found` 中应出现：
  - `orphan-dir-<inum>`

orphan symlink 回收验证建议：

1. 在宿主机上执行：

```sh
scripts/ext2_corrupt.sh orphan-symlink ext2.img
rm -f fs.img
make fs.img
```

2. 进入 xv6 后执行：

```sh
ext2check
ext2doctor recover
ext2check
```

期望现象：

- 初始 `ext2check` 会看到：
  - `unreachable allocated inode ... type=symlink`
  - `unreachable_inodes=1 files=0 dirs=0 other=1`
  - `blocks ... invalid=0`
- `ext2doctor recover` 会打印：
  - `repaired orphans ... unreachable_other=1 reclaimed_other=1`
- 再次 `ext2check` 后：
  - `unreachable_inodes=0`
  - `clean=yes errors=no`

block bitmap 漏标修复验证建议：

1. 在宿主机上执行：

```sh
scripts/ext2_corrupt.sh free-bitmap ext2.img
rm -f fs.img
make fs.img
```

2. 进入 xv6 后先执行：

```sh
ext2check
```

期望现象：

- `metadata` 行会出现 `bitmap_blocks` 与 `sb/gd` 不一致；
- `blocks` 行会出现 `free_bitmap=1`；
- `block_firsts` 行会给出具体块号；
- `block_first_inums` 行会给出对应 inode 号。

3. 单独修复入口：

```sh
ext2blkfix
ext2check
```

期望现象：

- `ext2blkfix` 会打印：
  - `repaired_block_bits=1`
  - `first_repaired_block=...`
  - `repairable=yes`
- 再次 `ext2check` 后：
  - `free_bitmap=0`
  - `block_groups_bad=0`
  - `metadata` 三层统计恢复一致
  - `clean=yes errors=no`

file + directory + symlink 混合 orphan 验证建议：

1. 在宿主机上执行：

```sh
scripts/ext2_corrupt.sh orphan-file ext2.img
scripts/ext2_corrupt.sh orphan-dir ext2.img
scripts/ext2_corrupt.sh orphan-symlink ext2.img
rm -f fs.img
make fs.img
```

2. 进入 xv6 后执行：

```sh
ext2repair
ext2check
ls /ext2/lost+found
```

期望现象：

- `ext2repair` 的 orphan 摘要会显示：
  - `unreachable_files=1`
  - `unreachable_dirs=1`
  - `unreachable_other=1`
  - `reclaimed_files=1`
  - `reclaimed_other=1`
  - `reattached_dirs=1`
- 若目录重挂后需要补 `nlink`，则 `post_orphan_tree` 会显示 `repaired_nlinks > 0`
- 再次 `ext2check` 后：
  - `unreachable_inodes=0`
  - `link_mismatches=0`
  - `clean=yes errors=no`

bad orphan invalid-block 回收验证建议：

1. 在宿主机上执行：

```sh
scripts/ext2_corrupt.sh orphan-invalid-file ext2.img
rm -f fs.img
make fs.img
```

2. 进入 xv6 后执行：

```sh
ext2check
ext2repair
ext2check
ext2doctor check
```

期望现象：

- 初始 `ext2check` 会看到：
  - `invalid=1`
  - `unreachable_inodes=1 files=1`
  - `first_invalid_inum` 指向坏 orphan inode
- `ext2repair` 的 orphan 摘要会显示：
  - `salvaged_bad_files=1`
  - `skipped_invalid=1`
  - `reclaimed_files=1`
- 修复后再次 `ext2check`：
  - `invalid=0`
  - `unreachable_inodes=0`
  - `clean=yes errors=no`
- `ext2doctor check` 最终输出 `decision=healthy`

bad orphan duplicate-block 自动恢复验证建议：

1. 在宿主机上执行：

```sh
scripts/ext2_corrupt.sh orphan-dup-file ext2.img
rm -f fs.img
make fs.img
```

2. 进入 xv6 后执行：

```sh
ext2check
ext2doctor recover
ext2check
```

期望现象：

- 初始 `ext2check` 会看到：
  - `dup=1`
  - `block_dup_pair prev=... current=...`
  - `unreachable_inodes=... files=...`
- `ext2doctor recover` 会先打印：
  - `repaired orphans ... salvaged_bad_files=... skipped_dup=...`
- 之后重新扫描应恢复为：
  - `dup=0`
  - `unreachable_inodes=0`
  - `decision=healthy`

reachable invalid-block file 自动摘除验证建议：

1. 在宿主机上执行：

```sh
scripts/ext2_corrupt.sh reachable-invalid-file ext2.img
rm -f fs.img
make fs.img
```

2. 进入 xv6 后执行：

```sh
ext2check
ext2doctor recover
ext2check
ext2doctor check
```

期望现象：

- 初始 `ext2check` 会看到：
  - `invalid=1`
  - `unreachable_inodes=0`
- `ext2doctor recover` 会先打印：
  - `detached bad path path=/invalid-live.txt ... became_orphan=yes`
  - 随后打印 `repaired orphans ... salvaged_bad_files=1 skipped_invalid=1`
- 最终再次 `ext2check`：
  - `invalid=0`
  - `unreachable_inodes=0`
  - `clean=yes errors=no`
- `ext2doctor check` 最终输出 `decision=healthy`

reachable duplicate-block file 聚合修复验证建议：

1. 在宿主机上执行：

```sh
scripts/ext2_corrupt.sh reachable-dup-file ext2.img
rm -f fs.img
make fs.img
```

2. 进入 xv6 后执行：

```sh
ext2check
ext2repair
ext2check
ext2doctor check
```

期望现象：

- 初始 `ext2check` 会看到：
  - `dup=1`
  - `unreachable_inodes=0`
- `ext2repair` 会先打印：
  - `detached_bad_path path=/dup-live.txt ... became_orphan=yes`
- 随后的 orphan 摘要会显示：
  - `salvaged_bad_files=1`
  - `skipped_dup=1`
  - `reclaimed_files=1`
- 最终再次 `ext2check`：
  - `dup=0`
  - `unreachable_inodes=0`
  - `clean=yes errors=no`
- `ext2doctor check` 最终输出 `decision=healthy`

reachable invalid-block symlink 自动恢复验证建议：

1. 在宿主机上执行：

```sh
scripts/ext2_corrupt.sh reachable-invalid-symlink ext2.img
rm -f fs.img
make fs.img
```

2. 进入 xv6 后执行：

```sh
ext2check
ext2doctor recover
ext2check
```

期望现象：

- 初始 `ext2check` 会看到：
  - `invalid=1`
  - `unreachable_inodes=0`
- `ext2doctor recover` 会先打印：
  - `detached bad path path=/invalid-live-link ... file_type=7`
  - 随后打印 `repaired orphans ... unreachable_other=1 salvaged_bad_other=1 reclaimed_other=1`
- 最终再次 `ext2check`：
  - `invalid=0`
  - `unreachable_inodes=0`
  - `clean=yes errors=no`

reachable duplicate-block hardlink 对聚合修复验证建议：

1. 在宿主机上执行：

```sh
scripts/ext2_corrupt.sh reachable-dup-hardlink ext2.img
rm -f fs.img
make fs.img
```

2. 进入 xv6 后执行：

```sh
ext2check
ext2repair
ext2check
ext2doctor check
```

期望现象：

- 初始 `ext2check` 会同时看到：
  - `dup=1`
  - `link_mismatches=1`
  - `unreachable_inodes=0`
- `ext2repair` 会先做一轮 safe tree repair，把硬链接 inode 的 `nlink` 修到可枚举状态；
- 然后连续输出两条：
  - `detached_bad_path path=/dup-hl-a.txt ...`
  - `detached_bad_path path=/dup-hl-b.txt ...`
- orphan 摘要中会看到：
  - `salvaged_bad_files=1`
  - `skipped_dup=1`
  - `reclaimed_files=1`
- 最终再次 `ext2check`：
  - `dup=0`
  - `link_mismatches=0`
  - `unreachable_inodes=0`
  - `clean=yes errors=no`
- `ext2doctor check` 最终输出 `decision=healthy`

free-bitmap + orphan regular file 组合修复验证建议：

1. 在宿主机上执行：

```sh
scripts/ext2_corrupt.sh free-bitmap ext2.img
scripts/ext2_corrupt.sh orphan-file ext2.img
rm -f fs.img
make fs.img
```

2. 进入 xv6 后执行：

```sh
ext2repair
ext2check
ext2doctor check
```

期望现象：

- `ext2repair` 的 block 摘要会显示：
  - `free_bitmap_before=1`
  - `repaired_block_bits=1`
- `ext2repair` 的 orphan 摘要会显示：
  - `unreachable_files=1`
  - `reclaimed_files=1`
- 最终 `ext2check` 恢复为：
  - `free_bitmap=0`
  - `unreachable_inodes=0`
  - `clean=yes errors=no`
- `ext2doctor check` 最终输出 `decision=healthy`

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

- `ext2error set` 之后，`ext2check` 应显示 `errors=yes clean=no`；
- 处于 error 状态时，`echo blocked >/ext2/blocked.txt` 应失败；
- 执行 `ext2repair` 后，即使这次没有统计字段需要修，也应把 error 位清掉；
- 修复后的 `ext2check` 应恢复为 `errors=no clean=yes`；
- 此后再次写入 `/ext2/recovered.txt` 应成功。

轻量目录树元数据修复验证建议：

1. 在宿主机上执行：

```sh
scripts/ext2_corrupt.sh filetype ext2.img
rm -f fs.img
make fs.img
```

2. 进入 xv6 后先执行：

```sh
ext2check
```

期望现象：

- `feature_consistency` 行显示 `filetype=mismatch`
- `feature_consistency_detail` 行显示 `filetype_mismatches > 0`

3. 手工修复入口：

```sh
ext2repairtree
ext2check
```

期望现象：

- `ext2repairtree` 会打印 `repaired_filetypes=...`
- 再次 `ext2check` 后，`filetype=ok`
- `filetype_mismatches=0`

4. 自动恢复入口：

```sh
ext2doctor recover
ext2check
```

期望现象：

- `ext2doctor recover` 会先打印 `repaired tree filetypes ...`
- 之后重新扫描并输出 `decision=healthy`
- 再次 `ext2check` 后，`filetype=ok`

`..` 与 `nlink` 修复验证建议：

1. 在宿主机上执行：

```sh
scripts/ext2_corrupt.sh tree-meta ext2.img
rm -f fs.img
make fs.img
```

2. 进入 xv6 后先执行：

```sh
ext2check
```

期望现象：

- 会出现 `..' inode mismatch`
- `link_mismatches > 0`

3. 自动恢复入口：

```sh
ext2doctor recover
ext2check
```

期望现象：

- `ext2doctor recover` 会打印：
  - `repaired tree ... dotdot=... nlinks=...`
- 再次 `ext2check` 后：
  - `errors=0`
  - `link_mismatches=0`

4. 组合修复入口：

```sh
scripts/ext2_corrupt.sh metadata ext2.img
scripts/ext2_corrupt.sh tree-meta ext2.img
rm -f fs.img
make fs.img
```

进入 xv6 后执行：

```sh
ext2repair
ext2check
```

期望现象：

- `ext2repair` 的 metadata 摘要恢复一致
- `ext2repair` 的 tree 摘要会显示 `repaired_dotdot` 和 `repaired_nlinks`
- `ext2check` 最终恢复为 `clean=yes errors=no`

缺失 `.` / `..` 修复验证建议：

1. 在宿主机上执行：

```sh
scripts/ext2_corrupt.sh tree-missing ext2.img
rm -f fs.img
make fs.img
```

2. 进入 xv6 后先执行：

```sh
ext2check
```

期望现象：

- 会出现 `missing '.'` 和 `missing '..'`
- `link_mismatches > 0`

3. 自动恢复入口：

```sh
ext2doctor recover
ext2check
```

期望现象：

- `ext2doctor recover` 会打印：
  - `added_dot=...`
  - `added_dotdot=...`
  - `nlinks=...`
- 再次 `ext2check` 后：
  - `errors=0`
  - `link_mismatches=0`
  - `typed_dirents` 恢复为正常数量

ext2doctor 恢复工作流验证命令：

```sh
ext2doctor check
ext2doctor quarantine
ext2doctor ack
echo doctor-ok >/ext2/doctor-ok.txt
cat /ext2/doctor-ok.txt
```

期望现象：

- 健康样本下 `ext2doctor check` 应报告 `decision=healthy`；
- 同时会输出 `tree ... errors=0 link_mismatches=0 unreachable=0 ... reserved_role_mismatches=0 feature_mismatches=0`；
- `ext2doctor quarantine` 之后，`ext2doctor ack` 应自动把状态恢复到 `clean=yes errors=no`；
- 之后再次写入 `/ext2/doctor-ok.txt` 应成功。

若需要验证“自动修统计型元数据”路径，可以像前面的 `ext2repair` 验证一样先故意破坏计数字段，再进入 xv6 执行：

```sh
ext2doctor recover
ext2check
```

期望现象：

- `ext2doctor recover` 会先报告 `metadata_bad=yes`；
- 若目录树与 feature/保留 inode 角色本身仍健康，则 `tree_bad=no`；
- 然后自动调用修复流程；
- 修复完成后 `ext2check` 的 `metadata` 行恢复一致。

若需要验证“统计型元数据 + orphan regular file”组合修复路径，可以在宿主机上依次执行：

```sh
scripts/ext2_corrupt.sh metadata ext2.img
scripts/ext2_corrupt.sh orphan-file ext2.img
rm -f fs.img
make fs.img
```

进入 xv6 后执行：

```sh
ext2repair
ext2check
```

期望现象：

- `ext2repair` 的 metadata 摘要会显示 `repaired_fields > 0`；
- `ext2repair` 的 orphan 摘要会显示：
  - `unreachable_files=1`
  - `reclaimed_files=1`
- 再次 `ext2check` 后：
  - metadata 三层统计恢复一致
  - `unreachable_inodes=0`
  - `clean=yes errors=no`

宿主机侧可使用以下脚本构造演示样本：

```sh
scripts/ext2_corrupt.sh metadata ext2.img
scripts/ext2_corrupt.sh set-error ext2.img
scripts/ext2_corrupt.sh clear-error ext2.img
```

典型演示流程：

1. `scripts/ext2_corrupt.sh metadata ext2.img`
2. `rm -f fs.img && make fs.img`
3. 进入 xv6 后执行：

```sh
ext2doctor recover
ext2check
```
