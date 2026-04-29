//
// File-system system calls.
// Mostly argument checking, since we don't trust
// user code, and calls into file.c and fs.c.
//

#include "types.h"
#include "riscv.h"
#include "defs.h"
#include "param.h"
#include "stat.h"
#include "spinlock.h"
#include "proc.h"
#include "fs.h"
#include "sleeplock.h"
#include "file.h"
#include "fcntl.h"
#include "ext2.h"

// Fetch the nth word-sized system call argument as a file descriptor
// and return both the descriptor and the corresponding struct file.
static int
argfd(int n, int *pfd, struct file **pf)
{
  int fd;
  struct file *f;

  argint(n, &fd);
  if(fd < 0 || fd >= NOFILE || (f=myproc()->ofile[fd]) == 0)
    return -1;
  if(pfd)
    *pfd = fd;
  if(pf)
    *pf = f;
  return 0;
}

// Allocate a file descriptor for the given file.
// Takes over file reference from caller on success.
static int
fdalloc(struct file *f)
{
  int fd;
  struct proc *p = myproc();

  for(fd = 0; fd < NOFILE; fd++){
    if(p->ofile[fd] == 0){
      p->ofile[fd] = f;
      return fd;
    }
  }
  return -1;
}

static int
ext2_user_mountpath(char *path, char *inner)
{
  int prefix_len;

  prefix_len = strlen(EXT2_MOUNT_PREFIX);
  if(strncmp(path, EXT2_MOUNT_PREFIX, prefix_len) != 0)
    return -1;
  if(path[prefix_len] != 0 && path[prefix_len] != '/')
    return -1;
  if(path[prefix_len] == 0){
    inner[0] = '/';
    inner[1] = 0;
  } else {
    safestrcpy(inner, path + prefix_len, MAXPATH);
  }
  return 0;
}

static void
set_ext2_cwd(struct proc *p, char *path)
{
  int prefix_len;
  int len;

  safestrcpy(p->ext2_cwd, path, sizeof(p->ext2_cwd));
  prefix_len = strlen(EXT2_MOUNT_PREFIX);
  len = strlen(p->ext2_cwd);
  while(len > prefix_len + 1 && p->ext2_cwd[len - 1] == '/'){
    p->ext2_cwd[len - 1] = 0;
    len--;
  }
  if(strncmp(p->ext2_cwd, "/ext2/", sizeof("/ext2/")) == 0)
    safestrcpy(p->ext2_cwd, EXT2_MOUNT_PREFIX, sizeof(p->ext2_cwd));
}

static int
resolve_proc_path(char *path, char *resolved)
{
  struct proc *p = myproc();
  char combined[MAXPATH];
  char elem[MAXPATH];
  int cwdlen, pathlen, outlen;
  char *src, *dst;

  if(path[0] == '/' || p->ext2_cwd[0] == 0){
    safestrcpy(resolved, path, MAXPATH);
    return 0;
  }

  cwdlen = strlen(p->ext2_cwd);
  pathlen = strlen(path);
  if(cwdlen + 1 + pathlen + 1 > MAXPATH)
    return -1;

  safestrcpy(combined, p->ext2_cwd, sizeof(combined));
  if(cwdlen == 0 || combined[cwdlen - 1] != '/'){
    combined[cwdlen] = '/';
    cwdlen++;
  }
  memmove(combined + cwdlen, path, pathlen + 1);

  dst = resolved;
  *dst++ = '/';
  *dst = 0;
  outlen = 1;
  src = combined;
  while(*src){
    int elen = 0;

    while(*src == '/')
      src++;
    if(*src == 0)
      break;
    while(*src != 0 && *src != '/'){
      if(elen + 1 >= sizeof(elem))
        return -1;
      elem[elen++] = *src++;
    }
    elem[elen] = 0;

    if(elen == 1 && elem[0] == '.')
      continue;
    if(elen == 2 && elem[0] == '.' && elem[1] == '.'){
      if(outlen > 1){
        dst--;
        while(dst > resolved && dst[-1] != '/')
          dst--;
        outlen = dst - resolved;
        *dst = 0;
      }
      continue;
    }

    if(outlen > 1){
      if(outlen + 1 + elen + 1 > MAXPATH)
        return -1;
      *dst++ = '/';
      outlen++;
    } else if(outlen + elen + 1 > MAXPATH){
      return -1;
    }
    memmove(dst, elem, elen);
    dst += elen;
    outlen += elen;
    *dst = 0;
  }

  if(outlen == 0){
    resolved[0] = '/';
    resolved[1] = 0;
  }
  return 0;
}

static int
resolve_exec_path(char *path, char *resolved)
{
  struct proc *p = myproc();
  int has_slash = 0;

  if(path[0] == '/'){
    safestrcpy(resolved, path, MAXPATH);
    return 0;
  }
  for(int i = 0; path[i]; i++){
    if(path[i] == '/'){
      has_slash = 1;
      break;
    }
  }
  if(p->ext2_cwd[0] != 0 && has_slash)
    return resolve_proc_path(path, resolved);

  safestrcpy(resolved, path, MAXPATH);
  return 0;
}

uint64
sys_dup(void)
{
  struct file *f;
  int fd;

  if(argfd(0, 0, &f) < 0)
    return -1;
  if((fd=fdalloc(f)) < 0)
    return -1;
  filedup(f);
  return fd;
}

uint64
sys_read(void)
{
  struct file *f;
  int n;
  uint64 p;

  argaddr(1, &p);
  argint(2, &n);
  if(argfd(0, 0, &f) < 0)
    return -1;
  return fileread(f, p, n);
}

uint64
sys_write(void)
{
  struct file *f;
  int n;
  uint64 p;
  
  argaddr(1, &p);
  argint(2, &n);
  if(argfd(0, 0, &f) < 0)
    return -1;

  return filewrite(f, p, n);
}

uint64
sys_close(void)
{
  int fd;
  struct file *f;

  if(argfd(0, &fd, &f) < 0)
    return -1;
  myproc()->ofile[fd] = 0;
  fileclose(f);
  return 0;
}

uint64
sys_fstat(void)
{
  struct file *f;
  uint64 st; // user pointer to struct stat

  argaddr(1, &st);
  if(argfd(0, 0, &f) < 0)
    return -1;
  return filestat(f, st);
}

// Create the path new as a link to the same inode as old.
uint64
sys_link(void)
{
  char name[DIRSIZ];
  char oldraw[MAXPATH], newraw[MAXPATH], old[MAXPATH], new[MAXPATH];
  struct inode *dp, *ip;
  struct ext2_fs efs;
  int oldext2, newext2;

  if(argstr(0, oldraw, MAXPATH) < 0 || argstr(1, newraw, MAXPATH) < 0)
    return -1;
  if(resolve_proc_path(oldraw, old) < 0 || resolve_proc_path(newraw, new) < 0)
    return -1;

  oldext2 = ext2_is_path(old);
  newext2 = ext2_is_path(new);
  if(oldext2 || newext2){
    if(!oldext2 || !newext2)
      return -1;
    begin_op();
    if(ext2_open_image(EXT2_IMAGE_PATH, &efs) < 0){
      end_op();
      return -1;
    }
    if(ext2_link_path(&efs, old + strlen(EXT2_MOUNT_PREFIX),
                      new + strlen(EXT2_MOUNT_PREFIX)) < 0){
      ext2_close_image(&efs);
      end_op();
      return -1;
    }
    end_op();
    ext2_sync(&efs);
    ext2_close_image(&efs);
    return 0;
  }

  begin_op();
  if((ip = namei(old)) == 0){
    end_op();
    return -1;
  }

  ilock(ip);
  if(ip->type == T_DIR){
    iunlockput(ip);
    end_op();
    return -1;
  }

  ip->nlink++;
  iupdate(ip);
  iunlock(ip);

  if((dp = nameiparent(new, name)) == 0)
    goto bad;
  ilock(dp);
  if(dp->dev != ip->dev || dirlink(dp, name, ip->inum) < 0){
    iunlockput(dp);
    goto bad;
  }
  iunlockput(dp);
  iput(ip);

  end_op();

  return 0;

bad:
  ilock(ip);
  ip->nlink--;
  iupdate(ip);
  iunlockput(ip);
  end_op();
  return -1;
}

// Is the directory dp empty except for "." and ".." ?
static int
isdirempty(struct inode *dp)
{
  int off;
  struct dirent de;

  for(off=2*sizeof(de); off<dp->size; off+=sizeof(de)){
    if(readi(dp, 0, (uint64)&de, off, sizeof(de)) != sizeof(de))
      panic("isdirempty: readi");
    if(de.inum != 0)
      return 0;
  }
  return 1;
}

uint64
sys_unlink(void)
{
  struct inode *ip, *dp;
  struct dirent de;
  struct ext2_fs efs;
  char name[DIRSIZ], raw[MAXPATH], path[MAXPATH];
  uint off;

  if(argstr(0, raw, MAXPATH) < 0)
    return -1;
  if(resolve_proc_path(raw, path) < 0)
    return -1;

  if(ext2_is_path(path)){
    begin_op();
    if(ext2_open_image(EXT2_IMAGE_PATH, &efs) < 0){
      end_op();
      return -1;
    }
    if(ext2_unlink_path(&efs, path + strlen(EXT2_MOUNT_PREFIX)) < 0){
      ext2_close_image(&efs);
      end_op();
      return -1;
    }
    end_op();
    ext2_sync(&efs);
    ext2_close_image(&efs);
    return 0;
  }

  begin_op();
  if((dp = nameiparent(path, name)) == 0){
    end_op();
    return -1;
  }

  ilock(dp);

  // Cannot unlink "." or "..".
  if(namecmp(name, ".") == 0 || namecmp(name, "..") == 0)
    goto bad;

  if((ip = dirlookup(dp, name, &off)) == 0)
    goto bad;
  ilock(ip);

  if(ip->nlink < 1)
    panic("unlink: nlink < 1");
  if(ip->type == T_DIR && !isdirempty(ip)){
    iunlockput(ip);
    goto bad;
  }

  memset(&de, 0, sizeof(de));
  if(writei(dp, 0, (uint64)&de, off, sizeof(de)) != sizeof(de))
    panic("unlink: writei");
  if(ip->type == T_DIR){
    dp->nlink--;
    iupdate(dp);
  }
  iunlockput(dp);

  ip->nlink--;
  iupdate(ip);
  iunlockput(ip);

  end_op();

  return 0;

bad:
  iunlockput(dp);
  end_op();
  return -1;
}

static struct inode*
create(char *path, short type, short major, short minor)
{
  struct inode *ip, *dp;
  char name[DIRSIZ];

  if((dp = nameiparent(path, name)) == 0)
    return 0;

  ilock(dp);

  if((ip = dirlookup(dp, name, 0)) != 0){
    iunlockput(dp);
    ilock(ip);
    if(type == T_FILE && (ip->type == T_FILE || ip->type == T_DEVICE))
      return ip;
    iunlockput(ip);
    return 0;
  }

  if((ip = ialloc(dp->dev, type)) == 0){
    iunlockput(dp);
    return 0;
  }

  ilock(ip);
  ip->major = major;
  ip->minor = minor;
  ip->nlink = 1;
  iupdate(ip);

  if(type == T_DIR){  // Create . and .. entries.
    // No ip->nlink++ for ".": avoid cyclic ref count.
    if(dirlink(ip, ".", ip->inum) < 0 || dirlink(ip, "..", dp->inum) < 0)
      goto fail;
  }

  if(dirlink(dp, name, ip->inum) < 0)
    goto fail;

  if(type == T_DIR){
    // now that success is guaranteed:
    dp->nlink++;  // for ".."
    iupdate(dp);
  }

  iunlockput(dp);

  return ip;

 fail:
  // something went wrong. de-allocate ip.
  ip->nlink = 0;
  iupdate(ip);
  iunlockput(ip);
  iunlockput(dp);
  return 0;
}

uint64
sys_open(void)
{
  char raw[MAXPATH], path[MAXPATH];
  int fd, omode;
  struct file *f;
  struct inode *ip;
  int n;

  argint(1, &omode);
  if((n = argstr(0, raw, MAXPATH)) < 0)
    return -1;
  if(resolve_proc_path(raw, path) < 0)
    return -1;

  if(ext2_is_path(path)){
    if((f = filealloc()) == 0 || (fd = fdalloc(f)) < 0){
      if(f)
        fileclose(f);
      return -1;
    }
    if(ext2_fopen(path, omode, f) < 0){
      myproc()->ofile[fd] = 0;
      fileclose(f);
      return -1;
    }
    return fd;
  }

  begin_op();

  if(omode & O_CREATE){
    ip = create(path, T_FILE, 0, 0);
    if(ip == 0){
      end_op();
      return -1;
    }
  } else {
    if((ip = namei(path)) == 0){
      end_op();
      return -1;
    }
    ilock(ip);
    if(ip->type == T_DIR && omode != O_RDONLY){
      iunlockput(ip);
      end_op();
      return -1;
    }
  }

  if(ip->type == T_DEVICE && (ip->major < 0 || ip->major >= NDEV)){
    iunlockput(ip);
    end_op();
    return -1;
  }

  if((f = filealloc()) == 0 || (fd = fdalloc(f)) < 0){
    if(f)
      fileclose(f);
    iunlockput(ip);
    end_op();
    return -1;
  }

  if(ip->type == T_DEVICE){
    f->type = FD_DEVICE;
    f->major = ip->major;
  } else {
    f->type = FD_INODE;
    f->off = 0;
  }
  f->ip = ip;
  f->readable = !(omode & O_WRONLY);
  f->writable = (omode & O_WRONLY) || (omode & O_RDWR);

  if((omode & O_TRUNC) && ip->type == T_FILE){
    itrunc(ip);
  }

  iunlock(ip);
  end_op();

  return fd;
}

uint64
sys_mkdir(void)
{
  char raw[MAXPATH], path[MAXPATH];
  struct inode *ip;
  struct ext2_fs efs;

  if(argstr(0, raw, MAXPATH) < 0)
    return -1;
  if(resolve_proc_path(raw, path) < 0)
    return -1;

  if(ext2_is_path(path)){
    begin_op();
    if(ext2_open_image(EXT2_IMAGE_PATH, &efs) < 0){
      end_op();
      return -1;
    }
    if(ext2_mkdir_path(&efs, path + strlen(EXT2_MOUNT_PREFIX)) < 0){
      ext2_close_image(&efs);
      end_op();
      return -1;
    }
    end_op();
    ext2_sync(&efs);
    ext2_close_image(&efs);
    return 0;
  }

  begin_op();
  if((ip = create(path, T_DIR, 0, 0)) == 0){
    end_op();
    return -1;
  }
  iunlockput(ip);
  end_op();
  return 0;
}

uint64
sys_mknod(void)
{
  struct inode *ip;
  char raw[MAXPATH], path[MAXPATH];
  int major, minor;

  argint(1, &major);
  argint(2, &minor);
  if((argstr(0, raw, MAXPATH)) < 0 ||
     resolve_proc_path(raw, path) < 0)
    return -1;
  if(ext2_is_path(path))
    return -1;

  begin_op();
  if((ip = create(path, T_DEVICE, major, minor)) == 0){
    end_op();
    return -1;
  }
  iunlockput(ip);
  end_op();
  return 0;
}

uint64
sys_chdir(void)
{
  char raw[MAXPATH], path[MAXPATH], inner[MAXPATH];
  struct inode *ip;
  struct ext2_fs efs;
  struct ext2_inode_ref *eip;
  struct proc *p = myproc();

  if(argstr(0, raw, MAXPATH) < 0)
    return -1;
  if(resolve_proc_path(raw, path) < 0)
    return -1;

  if(ext2_is_path(path)){
    if(ext2_user_mountpath(path, inner) < 0)
      return -1;
    begin_op();
    if(ext2_open_image(EXT2_IMAGE_PATH, &efs) < 0){
      end_op();
      return -1;
    }
    if((eip = ext2_namei(&efs, inner)) == 0){
      ext2_close_image(&efs);
      end_op();
      return -1;
    }
    if(ext2_ilock(eip) < 0){
      ext2_iput(eip);
      ext2_close_image(&efs);
      end_op();
      return -1;
    }
    if((eip->din.i_mode & EXT2_S_IFMT) != EXT2_S_IFDIR){
      ext2_iunlock(eip);
      ext2_iput(eip);
      ext2_close_image(&efs);
      end_op();
      return -1;
    }
    ext2_iunlock(eip);
    ext2_iput(eip);
    ext2_close_image(&efs);
    end_op();
    set_ext2_cwd(p, path);
    return 0;
  }

  begin_op();
  if((ip = namei(path)) == 0){
    end_op();
    return -1;
  }
  ilock(ip);
  if(ip->type != T_DIR){
    iunlockput(ip);
    end_op();
    return -1;
  }
  iunlock(ip);
  iput(p->cwd);
  end_op();
  p->cwd = ip;
  p->ext2_cwd[0] = 0;
  return 0;
}

uint64
sys_exec(void)
{
  char raw[MAXPATH], path[MAXPATH], *argv[MAXARG];
  int i;
  uint64 uargv, uarg;

  argaddr(1, &uargv);
  if(argstr(0, raw, MAXPATH) < 0) {
    return -1;
  }
  if(resolve_exec_path(raw, path) < 0) {
    return -1;
  }
  memset(argv, 0, sizeof(argv));
  for(i=0;; i++){
    if(i >= NELEM(argv)){
      goto bad;
    }
    if(fetchaddr(uargv+sizeof(uint64)*i, (uint64*)&uarg) < 0){
      goto bad;
    }
    if(uarg == 0){
      argv[i] = 0;
      break;
    }
    argv[i] = kalloc();
    if(argv[i] == 0)
      goto bad;
    if(fetchstr(uarg, argv[i], PGSIZE) < 0)
      goto bad;
  }

  int ret = exec(path, argv);

  for(i = 0; i < NELEM(argv) && argv[i] != 0; i++)
    kfree(argv[i]);

  return ret;

 bad:
  for(i = 0; i < NELEM(argv) && argv[i] != 0; i++)
    kfree(argv[i]);
  return -1;
}

uint64
sys_pipe(void)
{
  uint64 fdarray; // user pointer to array of two integers
  struct file *rf, *wf;
  int fd0, fd1;
  struct proc *p = myproc();

  argaddr(0, &fdarray);
  if(pipealloc(&rf, &wf) < 0)
    return -1;
  fd0 = -1;
  if((fd0 = fdalloc(rf)) < 0 || (fd1 = fdalloc(wf)) < 0){
    if(fd0 >= 0)
      p->ofile[fd0] = 0;
    fileclose(rf);
    fileclose(wf);
    return -1;
  }
  if(copyout(p->pagetable, fdarray, (char*)&fd0, sizeof(fd0)) < 0 ||
     copyout(p->pagetable, fdarray+sizeof(fd0), (char *)&fd1, sizeof(fd1)) < 0){
    p->ofile[fd0] = 0;
    p->ofile[fd1] = 0;
    fileclose(rf);
    fileclose(wf);
    return -1;
  }
  return 0;
}
