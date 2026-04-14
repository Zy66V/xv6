#include "kernel/types.h"
#include "kernel/fcntl.h"
#include "user/user.h"
#include "kernel/riscv.h"

int
main(int argc, char *argv[])
{
  char *p;

  // 根据 syscall 实验中的 fork/exec/wait 页面分配与回收顺序，
  // secret 写入密码的那一页会在这里重新作为第 17 个新申请页面返回。
  p = sbrk(17 * PGSIZE);
  if(p == (char *)-1)
    exit(1);

  p += 16 * PGSIZE;
  write(2, p + 32, 8);
  exit(0);
}
