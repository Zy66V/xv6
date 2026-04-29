# ext2 与 xv6 原生文件描述符路径的透明接入

## 设计目的

前面阶段的 ext2 访问方式以 `ls_ext2`、`cat_ext2`、`write_ext2`、`sync_ext2` 等专用接口为主，便于验证模块能力，但仍然和 xv6 现有用户程序存在割裂。为了逐步消除这一点，本阶段优先解决：

- 让 ext2 能接入 xv6 现有的 `open/read/write/close/fstat`
- 尽量不破坏 xv6 原生文件系统和启动主路径
- 暂时不把“创建文件/目录、分配 block/inode”等高风险能力一起塞进同一补丁

因此本阶段采用了一个折中但工程上稳妥的方案：

- 引入虚拟挂载前缀 `/ext2`
- 路径以 `/ext2` 或 `/ext2/...` 开头时，不再走 xv6 原生 `namei`
- 而是由 ext2 模块把它映射到镜像文件 `/ext2.img` 内部路径，再返回一个 ext2 类型的文件描述符

这样之后可以直接使用未修改的用户程序：

- `cat /ext2/hello.txt`
- `ls /ext2`
- `cat /ext2/demo/note.txt`
- `echo text >/ext2/hello.txt`

## 关键数据结构

主要改动涉及：

- [kernel/file.h](/home/zy/xv6-labs-2024/kernel/file.h)
  - 新增 `FD_EXT2`
  - 新增 `struct ext2_file *ext2`
- [kernel/ext2.h](/home/zy/xv6-labs-2024/kernel/ext2.h)
  - 新增 `EXT2_MOUNT_PREFIX`
  - 新增 `EXT2_IMAGE_PATH`
  - 新增 `struct ext2_file`

`struct ext2_file` 内部保存：

- `struct ext2_fs fs`
- `struct ext2_inode_ref *ip`

也就是说，一个 ext2 文件描述符同时持有：

1. 这次访问对应的 ext2 镜像上下文；
2. 当前打开对象的 ext2 inode 引用。

这里还有一个实现上的关键点：

- ext2 inode 缓存项会在多个 `open()` 返回的 ext2 fd 之间共享；
- 因此不能把 inode 永久绑定到某一次打开动作对应的 `fs` 上下文；
- 当前实现采用“每次 `fstat/read/write` 前重新把 inode 绑定到当前 fd 的 ext2 上下文”的方式，避免目录遍历过程中被后续 `stat()` 临时打开的 fd 覆盖上下文。

## 执行流程

### 1. open 路径

`sys_open()` 先判断路径是否命中 `/ext2` 前缀：

- 如果不是，继续走 xv6 原生 `namei/create`
- 如果是，则进入 `ext2_fopen()`

`ext2_fopen()` 的流程是：

1. 把 `/ext2/...` 映射为 ext2 镜像内部路径，例如：
   - `/ext2` -> `/`
   - `/ext2/hello.txt` -> `/hello.txt`
2. 打开根文件系统中的 `/ext2.img`
3. 在镜像内执行 `ext2_namei()`
4. 根据打开对象类型初始化 `FD_EXT2`
5. 若带 `O_TRUNC` 且对象是普通文件，则将大小置 0

### 2. read 路径

`fileread()` 新增 `FD_EXT2` 分支并转发到 `ext2_fread()`。

对于普通文件：

- 直接调用 `ext2_readi()`

对于目录：

- 需要把 ext2 的变长目录项转换成 xv6 用户程序可理解的固定大小 `struct dirent`
- 因此 `ls` 这类老程序无需修改，也能正确读取 `/ext2` 下的目录

### 3. write 路径

`filewrite()` 新增 `FD_EXT2` 分支并转发到 `ext2_fwrite()`。

当前写入仍然遵循阶段 11 的边界：

- 支持已有文件写入
- 支持已有已分配块范围内更新
- 不支持新的 block / inode 分配

### 4. close 路径

`fileclose()` 在 `FD_EXT2` 分支调用 `ext2_fclose()`。

这里做了一个对“透明语义”很重要的处理：

- 关闭 ext2 文件描述符时会对对应 ext2 镜像执行一次 `ext2_sync()`

这样用户使用 `echo ... >/ext2/file` 后，即使没有手工执行 `sync_ext2`，close 也会把当前文件描述符关联的 dirty 数据刷回，更符合原生文件接口的直觉。

### 5. fstat 路径

`filestat()` 新增 `FD_EXT2` 分支并转发到 `ext2_fstat()`。

返回给用户态的仍是 xv6 原生 `struct stat`，因此：

- `stat()`
- `fstat()`
- `ls`

都能直接复用。

## 与后续工作的关系

这一阶段解决的是“接口割裂”问题，但没有试图一次性解决所有 ext2 元数据更新问题。它的价值在于：

- 为后续 `mkdir/open/create/unlink` 逐步接入打下了文件描述符层基础
- 让现有 xv6 用户程序开始能够直接访问 ext2
- 把 ext2 从“专用命令演示”推进到“部分透明接入”状态
- 顺手暴露并修复了“共享 inode 缓存 + 多 fd 访问”这一类后续写路径也会遇到的上下文一致性问题

后续如果继续优化，可以沿着下面顺序推进：

1. 支持 ext2 的 create/mkdir 所需分配器
2. 支持目录项增删和 block/inode bitmap 更新
3. 扩展块映射到二级间接块和更一般的 block size
4. 继续强化 crash consistency 和恢复策略

## 当前限制

本阶段虽然已经接入了原生 `open/read/write/close/fstat`，但仍有明确边界：

- 当前透明接入只对 `/ext2` 前缀生效
- 已支持 `chdir /ext2`，并会把后续相对路径的 `open/mkdir/unlink/link` 解析到 ext2 当前目录
- 已支持执行 `/ext2/...` 下的 ELF 程序；若当前目录在 ext2 中，则 `./prog`、`sub/prog` 这类显式带 `/` 的相对 `exec` 也会解析到 ext2
- `O_CREATE` 目前还不能在 ext2 中创建不存在的新文件
- 当前 `O_TRUNC` 只做逻辑截断，不回收原有数据块
- 目录写入、创建目录、删除目录项仍未实现

这里还有一个刻意保留的兼容边界：

- 裸命令名（如 `ls`、`cat`、`echo`）仍按 xv6 原生 `exec("name", ...)` 语义查找，便于 shell 在 `cd /ext2` 后继续执行根文件系统中的用户程序；
- 若希望执行 ext2 中的程序，需要使用绝对路径 `/ext2/prog`，或在 ext2 当前目录中使用 `./prog`、`sub/prog` 这类显式带 `/` 的路径。

也就是说，这一阶段重点是“先把文件描述符接口打通”，而不是宣称 ext2 已经完全替代 xv6 原生文件系统。
