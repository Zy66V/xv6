# ext2 测试样本

本目录保存阶段 9 之后使用的 ext2 样本资产。

- `payload/`：写入 ext2 镜像的宿主机侧样本文件
- `sample.ext2`：通过 `scripts/mkext2_sample.sh` 生成的 1KiB block ext2 测试镜像

生成方式：

```bash
./scripts/mkext2_sample.sh
```

当前样本设计目标：

- 魔数与超级块字段可被 `kernel/ext2.c` 识别
- 根目录包含 `hello.txt` 和 `demo/`
- 目录遍历时可以观察 `.`、`..`、`lost+found`、`hello.txt`、`demo`
