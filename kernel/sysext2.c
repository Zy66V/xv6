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

static int
copyout_uints(uint64 dst, uint *vals, int n)
{
  if(copyout(myproc()->pagetable, dst, (char *)vals, n * sizeof(*vals)) < 0)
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
sys_ext2istat(void)
{
  char image[MAXPATH];
  uint64 ustat;
  struct ext2_fs fs;
  struct ext2_inode_ref *ip;
  struct ext2stat st;
  int inum;
  int ret = -1;

  if(argstr(0, image, sizeof(image)) < 0)
    return -1;
  argint(1, &inum);
  argaddr(2, &ustat);
  if(inum <= 0)
    return -1;

  begin_op();
  if(ext2_open_image(image, &fs) < 0)
    goto out;
  if((ip = ext2_iget(&fs, inum)) == 0)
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
sys_ext2readdirat(void)
{
  char image[MAXPATH], path[MAXPATH];
  uint64 uents, uoff;
  int maxent, n, cap, ret = -1;
  char *page;
  struct ext2dirent *ents;
  struct ext2_fs fs;
  struct ext2_inode_ref *ip;
  uint off;
  uint64 off64;

  if(argstr(0, image, sizeof(image)) < 0 ||
     argstr(1, path, sizeof(path)) < 0){
    return -1;
  }
  argaddr(2, &uents);
  argint(3, &maxent);
  argaddr(4, &uoff);
  if(maxent <= 0)
    return -1;
  if(fetchaddr(uoff, &off64) < 0)
    return -1;
  off = off64;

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

  n = ext2_readdir_from(ip, ents, cap, &off);
  ext2_iput(ip);
  if(n < 0)
    goto close;
  if(copyout_ext2ents(uents, ents, n) < 0)
    goto close;
  if(copyout(myproc()->pagetable, uoff, (char *)&off, sizeof(off)) < 0)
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
sys_ext2allocinodes(void)
{
  char image[MAXPATH];
  uint64 uinums, ustart;
  int maxent, n, cap, ret = -1;
  char *page;
  struct ext2_fs fs;
  uint start;
  uint64 start64;

  if(argstr(0, image, sizeof(image)) < 0)
    return -1;
  argaddr(1, &uinums);
  argint(2, &maxent);
  argaddr(3, &ustart);
  if(maxent <= 0)
    return -1;
  if(fetchaddr(ustart, &start64) < 0)
    return -1;
  start = start64;

  page = kalloc();
  if(page == 0)
    return -1;
  cap = PGSIZE / sizeof(uint);
  if(maxent < cap)
    cap = maxent;

  begin_op();
  if(ext2_open_image(image, &fs) < 0)
    goto out;
  n = ext2_allocated_inodes_from(&fs, (uint *)page, cap, &start);
  if(n < 0)
    goto close;
  if(copyout_uints(uinums, (uint *)page, n) < 0)
    goto close;
  if(copyout(myproc()->pagetable, ustart, (char *)&start, sizeof(start)) < 0)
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
  if(ext2_open_image(image, &fs) < 0){
    end_op();
    return -1;
  }
  end_op();

  ret = ext2_sync(&fs);
  ext2_close_image(&fs);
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

uint64
sys_ext2sbinfo(void)
{
  char image[MAXPATH];
  uint64 uinfo;
  struct ext2_fs fs;
  struct ext2sbinfo info;

  if(argstr(0, image, sizeof(image)) < 0)
    return -1;
  argaddr(1, &uinfo);

  begin_op();
  if(ext2_open_image(image, &fs) < 0){
    end_op();
    return -1;
  }
  end_op();

  memset(&info, 0, sizeof(info));
  info.block_size = fs.block_size;
  info.blocks_count = fs.sb.s_blocks_count;
  info.free_blocks_count = fs.sb.s_free_blocks_count;
  info.inodes_count = fs.sb.s_inodes_count;
  info.free_inodes_count = fs.sb.s_free_inodes_count;
  info.groups_count = fs.groups_count;
  info.first_ino = fs.sb.s_first_ino;
  info.feature_compat = fs.sb.s_feature_compat;
  info.feature_incompat = fs.sb.s_feature_incompat;
  info.feature_ro_compat = fs.sb.s_feature_ro_compat;
  info.state = fs.sb.s_state;
  info.clean = (fs.sb.s_state & EXT2_VALID_FS) != 0;
  info.had_errors = (fs.sb.s_state & EXT2_ERROR_FS) != 0;
  ext2_close_image(&fs);

  if(copyout(myproc()->pagetable, uinfo, (char *)&info, sizeof(info)) < 0)
    return -1;
  return 0;
}

uint64
sys_ext2scanmeta(void)
{
  char image[MAXPATH];
  uint64 uinfo;
  struct ext2_fs fs;
  struct ext2scaninfo info;

  if(argstr(0, image, sizeof(image)) < 0)
    return -1;
  argaddr(1, &uinfo);

  begin_op();
  if(ext2_open_image(image, &fs) < 0){
    end_op();
    return -1;
  }
  if(ext2_scan_metadata(&fs, &info) < 0){
    ext2_close_image(&fs);
    end_op();
    return -1;
  }
  ext2_close_image(&fs);
  end_op();

  if(copyout(myproc()->pagetable, uinfo, (char *)&info, sizeof(info)) < 0)
    return -1;
  return 0;
}

uint64
sys_ext2scanblocks(void)
{
  char image[MAXPATH];
  uint64 uinfo;
  struct ext2_fs fs;
  struct ext2blockscaninfo info;

  if(argstr(0, image, sizeof(image)) < 0)
    return -1;
  argaddr(1, &uinfo);

  begin_op();
  if(ext2_open_image(image, &fs) < 0){
    end_op();
    return -1;
  }
  if(ext2_scan_block_refs(&fs, &info) < 0){
    ext2_close_image(&fs);
    end_op();
    return -1;
  }
  ext2_close_image(&fs);
  end_op();

  if(copyout(myproc()->pagetable, uinfo, (char *)&info, sizeof(info)) < 0)
    return -1;
  return 0;
}

uint64
sys_ext2repairmeta(void)
{
  char image[MAXPATH];
  uint64 uinfo;
  struct ext2_fs fs;
  struct ext2repairinfo info;
  int synced;

  if(argstr(0, image, sizeof(image)) < 0)
    return -1;
  argaddr(1, &uinfo);

  begin_op();
  if(ext2_open_image(image, &fs) < 0){
    end_op();
    return -1;
  }
  if(ext2_repair_metadata(&fs, &info) < 0){
    ext2_close_image(&fs);
    end_op();
    return -1;
  }
  end_op();

  synced = ext2_sync(&fs);
  if(synced < 0){
    ext2_close_image(&fs);
    return -1;
  }
  info.sync_flushed = synced;
  info.state_after = fs.sb.s_state;
  info.clean_after = (fs.sb.s_state & EXT2_VALID_FS) != 0;
  info.had_errors_after = (fs.sb.s_state & EXT2_ERROR_FS) != 0;
  ext2_close_image(&fs);

  if(copyout(myproc()->pagetable, uinfo, (char *)&info, sizeof(info)) < 0)
    return -1;
  return 0;
}

uint64
sys_ext2seterror(void)
{
  char image[MAXPATH];
  int clear;
  struct ext2_fs fs;
  int ret;
  int synced = 0;

  if(argstr(0, image, sizeof(image)) < 0)
    return -1;
  argint(1, &clear);

  begin_op();
  if(ext2_open_image(image, &fs) < 0){
    end_op();
    return -1;
  }
  ret = ext2_set_error_state(&fs, clear != 0);
  if(ret >= 0 && clear != 0)
    synced = ext2_sync(&fs);
  ext2_close_image(&fs);
  end_op();
  if(ret >= 0 && clear != 0 && synced < 0)
    return -1;
  return ret;
}

uint64
sys_ext2repairtree(void)
{
  char image[MAXPATH];
  uint64 uinfo;
  struct ext2_fs fs;
  struct ext2treefixinfo info;
  int synced;

  if(argstr(0, image, sizeof(image)) < 0)
    return -1;
  argaddr(1, &uinfo);

  begin_op();
  if(ext2_open_image(image, &fs) < 0){
    end_op();
    return -1;
  }
  if(ext2_repair_dirent_filetypes(&fs, &info) < 0){
    ext2_close_image(&fs);
    end_op();
    return -1;
  }
  end_op();

  synced = ext2_sync(&fs);
  if(synced < 0){
    ext2_close_image(&fs);
    return -1;
  }
  info.sync_flushed = synced;
  info.state_after = fs.sb.s_state;
  info.clean_after = (fs.sb.s_state & EXT2_VALID_FS) != 0;
  info.had_errors_after = (fs.sb.s_state & EXT2_ERROR_FS) != 0;
  ext2_close_image(&fs);

  if(copyout(myproc()->pagetable, uinfo, (char *)&info, sizeof(info)) < 0)
    return -1;
  return 0;
}

uint64
sys_ext2repairorphans(void)
{
  char image[MAXPATH];
  uint64 uinfo;
  struct ext2_fs fs;
  struct ext2orphanfixinfo info;
  int synced;

  if(argstr(0, image, sizeof(image)) < 0)
    return -1;
  argaddr(1, &uinfo);

  begin_op();
  if(ext2_open_image(image, &fs) < 0){
    end_op();
    return -1;
  }
  if(ext2_reclaim_orphan_files(&fs, &info) < 0){
    ext2_close_image(&fs);
    end_op();
    return -1;
  }
  end_op();

  synced = ext2_sync(&fs);
  if(synced < 0){
    ext2_close_image(&fs);
    return -1;
  }
  info.sync_flushed = synced;
  info.state_after = fs.sb.s_state;
  info.clean_after = (fs.sb.s_state & EXT2_VALID_FS) != 0;
  info.had_errors_after = (fs.sb.s_state & EXT2_ERROR_FS) != 0;
  ext2_close_image(&fs);

  if(copyout(myproc()->pagetable, uinfo, (char *)&info, sizeof(info)) < 0)
    return -1;
  return 0;
}

uint64
sys_ext2repairblocks(void)
{
  char image[MAXPATH];
  uint64 uinfo;
  struct ext2_fs fs;
  struct ext2blockfixinfo info;
  int synced;

  if(argstr(0, image, sizeof(image)) < 0)
    return -1;
  argaddr(1, &uinfo);

  begin_op();
  if(ext2_open_image(image, &fs) < 0){
    end_op();
    return -1;
  }
  if(ext2_repair_block_bitmap(&fs, &info) < 0){
    ext2_close_image(&fs);
    end_op();
    return -1;
  }
  end_op();

  synced = ext2_sync(&fs);
  if(synced < 0){
    ext2_close_image(&fs);
    return -1;
  }
  info.sync_flushed = synced;
  info.state_after = fs.sb.s_state;
  info.clean_after = (fs.sb.s_state & EXT2_VALID_FS) != 0;
  info.had_errors_after = (fs.sb.s_state & EXT2_ERROR_FS) != 0;
  ext2_close_image(&fs);

  if(copyout(myproc()->pagetable, uinfo, (char *)&info, sizeof(info)) < 0)
    return -1;
  return 0;
}

uint64
sys_ext2detach(void)
{
  char image[MAXPATH], path[MAXPATH];
  uint64 uinfo;
  struct ext2_fs fs;
  struct ext2detachinfo info;
  int synced;

  if(argstr(0, image, sizeof(image)) < 0)
    return -1;
  if(argstr(1, path, sizeof(path)) < 0)
    return -1;
  argaddr(2, &uinfo);

  begin_op();
  if(ext2_open_image(image, &fs) < 0){
    end_op();
    return -1;
  }
  if(ext2_detach_path(&fs, path, &info) < 0){
    ext2_close_image(&fs);
    end_op();
    return -1;
  }
  end_op();

  synced = ext2_sync(&fs);
  if(synced < 0){
    ext2_close_image(&fs);
    return -1;
  }
  info.sync_flushed = synced;
  info.state_after = fs.sb.s_state;
  info.clean_after = (fs.sb.s_state & EXT2_VALID_FS) != 0;
  info.had_errors_after = (fs.sb.s_state & EXT2_ERROR_FS) != 0;
  ext2_close_image(&fs);

  if(copyout(myproc()->pagetable, uinfo, (char *)&info, sizeof(info)) < 0)
    return -1;
  return 0;
}
