#include "types.h"
#include "riscv.h"
#include "defs.h"
#include "param.h"
#include "spinlock.h"
#include "sleeplock.h"
#include "proc.h"
#include "ext2.h"
#include "ext2fs.h"

static int
copyout_ext2ents(uint64 dst, struct ext2dirent *ents, int n)
{
  if(copyout(myproc()->pagetable, dst, (char *)ents, n * sizeof(*ents)) < 0)
    return -1;
  return 0;
}

uint64
sys_ext2stat(void)
{
  char image[MAXPATH], path[MAXPATH];
  uint64 ustat;
  struct ext2_fs fs;
  struct ext2_inode_ref *ip;
  struct ext2stat st;
  int ret = -1;

  if(argstr(0, image, sizeof(image)) < 0 ||
     argstr(1, path, sizeof(path)) < 0){
    return -1;
  }
  argaddr(2, &ustat);

  begin_op();
  if(ext2_open_image(image, &fs) < 0)
    goto out;
  if((ip = ext2_namei(&fs, path)) == 0)
    goto close;

  ext2_stati(ip, &st);
  ext2_iput(ip);
  if(copyout(myproc()->pagetable, ustat, (char *)&st, sizeof(st)) < 0)
    goto close;
  ret = 0;

close:
  ext2_close_image(&fs);
out:
  end_op();
  return ret;
}

uint64
sys_ext2readdir(void)
{
  char image[MAXPATH], path[MAXPATH];
  uint64 uents;
  int maxent, n, cap, ret = -1;
  char *page;
  struct ext2dirent *ents;
  struct ext2_fs fs;
  struct ext2_inode_ref *ip;

  if(argstr(0, image, sizeof(image)) < 0 ||
     argstr(1, path, sizeof(path)) < 0){
    return -1;
  }
  argaddr(2, &uents);
  argint(3, &maxent);
  if(maxent <= 0)
    return -1;

  page = kalloc();
  if(page == 0)
    return -1;
  cap = PGSIZE / sizeof(struct ext2dirent);
  if(maxent < cap)
    cap = maxent;
  ents = (struct ext2dirent *)page;

  begin_op();
  if(ext2_open_image(image, &fs) < 0)
    goto out;
  if((ip = ext2_namei(&fs, path)) == 0)
    goto close;

  n = ext2_readdir(ip, ents, cap);
  ext2_iput(ip);
  if(n < 0)
    goto close;
  if(copyout_ext2ents(uents, ents, n) < 0)
    goto close;
  ret = n;

close:
  ext2_close_image(&fs);
out:
  end_op();
  kfree(page);
  return ret;
}

uint64
sys_ext2read(void)
{
  char image[MAXPATH], path[MAXPATH];
  uint64 ubuf;
  int off, n, ret = -1;
  struct ext2_fs fs;
  struct ext2_inode_ref *ip;

  if(argstr(0, image, sizeof(image)) < 0 ||
     argstr(1, path, sizeof(path)) < 0){
    return -1;
  }
  argaddr(2, &ubuf);
  argint(3, &off);
  argint(4, &n);
  if(off < 0 || n < 0)
    return -1;

  begin_op();
  if(ext2_open_image(image, &fs) < 0)
    goto out;
  if((ip = ext2_namei(&fs, path)) == 0)
    goto close;

  ret = ext2_readi(ip, 1, ubuf, off, n);
  ext2_iput(ip);

close:
  ext2_close_image(&fs);
out:
  end_op();
  return ret;
}

uint64
sys_ext2write(void)
{
  char image[MAXPATH], path[MAXPATH];
  uint64 ubuf;
  int off, n, ret = -1;
  struct ext2_fs fs;
  struct ext2_inode_ref *ip;

  if(argstr(0, image, sizeof(image)) < 0 ||
     argstr(1, path, sizeof(path)) < 0)
    return -1;
  argaddr(2, &ubuf);
  argint(3, &off);
  argint(4, &n);
  if(off < 0 || n < 0)
    return -1;

  begin_op();
  if(ext2_open_image(image, &fs) < 0)
    goto out;
  if((ip = ext2_namei(&fs, path)) == 0)
    goto close;

  ret = ext2_writei(ip, 1, ubuf, off, n);
  ext2_iput(ip);

close:
  ext2_close_image(&fs);
out:
  end_op();
  return ret;
}

uint64
sys_ext2sync(void)
{
  char image[MAXPATH];
  struct ext2_fs fs;
  int ret = -1;

  if(argstr(0, image, sizeof(image)) < 0)
    return -1;

  begin_op();
  if(ext2_open_image(image, &fs) < 0)
    goto out;
  ret = ext2_sync(&fs);
  ext2_close_image(&fs);
out:
  end_op();
  return ret;
}

uint64
sys_ext2cacheinfo(void)
{
  uint64 ustats;
  struct ext2cacheinfo stats;

  argaddr(0, &ustats);
  ext2_cache_info(&stats);
  if(copyout(myproc()->pagetable, ustats, (char *)&stats, sizeof(stats)) < 0)
    return -1;
  return 0;
}
