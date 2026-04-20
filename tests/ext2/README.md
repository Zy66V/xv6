# ext2 测试样本

本目录保存阶段 9/10 之后使用的 ext2 样本资产。

- `payload/`：写入 ext2 镜像的宿主机侧样本文件
- `sample.ext2`：手动执行脚本时可生成的 1KiB block ext2 测试镜像
- 仓库根目录的 `ext2.img`：`make` 时自动生成，并被打包进 xv6 的 `fs.img`

生成方式：

```bash
./scripts/mkext2_sample.sh
./scripts/mkext2_sample.sh ext2.img
```

当前样本设计目标：

- 魔数与超级块字段可被 `kernel/ext2.c` 识别
- 根目录包含 `hello.txt`、`demo/`、`rw.txt`、`seq.txt`
- 目录遍历时可以观察 `.`、`..`、`lost+found`、`hello.txt`、`demo`
- xv6 用户态可通过 `ls_ext2` 和 `cat_ext2` 对 `ext2.img` 做只读验证
- xv6 用户态可通过 `write_ext2`、`sync_ext2`、`ext2bench` 做写入、flush 和统计验证
