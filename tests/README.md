# tests 目录说明

本目录用于逐步沉淀毕业设计自己的测试资产，和 xv6 原始实验测试形成互补，建议后续按如下方式扩展：

- 启动与 smoke test
- syscall / pgtbl / traps / cow / lock / net 回归测试
- ext2 只读功能测试
- ext2 写路径测试
- 缓冲命中率、预读、延迟写统计测试

当前已补充：

- `tests/ext2/`：ext2 只读原型阶段使用的样例镜像与 payload 目录
- 根目录构建产物 `ext2.img`：会在 `make` 时自动生成并打包进 xv6 的 `fs.img`
- `ext2bench` / `write_ext2` / `sync_ext2`：阶段 11 的功能与压力测试入口

其余测试资产继续按阶段逐步补齐。
