#include "types.h"
#include "param.h"
#include "memlayout.h"
#include "riscv.h"
#include "debug.h"
#include "spinlock.h"
#include "sleeplock.h"
#include "proc.h"
#include "defs.h"
#include "elf.h"
#include "ext2.h"

static int loadseg(pde_t *, uint64, struct inode *, uint, uint);
static int loadseg_ext2(pde_t *, uint64, struct ext2_inode_ref *, uint, uint);
static int exec_ext2_mountpath(char *, char *);

int flags2perm(int flags)
{
    int perm = 0;
    if(flags & 0x1)
      perm = PTE_X;
    if(flags & 0x2)
      perm |= PTE_W;
    return perm;
}

int
exec(char *path, char **argv)
{
  char *s, *last;
  int i, off;
  uint64 argc, sz = 0, sp, ustack[MAXARG], stackbase;
  struct elfhdr elf;
  struct inode *ip;
  struct ext2_fs efs;
  struct ext2_inode_ref *eip;
  char inner[MAXPATH];
  struct proghdr ph;
  pagetable_t pagetable = 0, oldpagetable;
  struct proc *p = myproc();
  int isext2;
  int opactive;

  ip = 0;
  eip = 0;
  isext2 = ext2_is_path(path);
  opactive = 1;

  begin_op();

  // 先解析路径拿到 inode，再按 ELF program header 重建新的用户地址空间。
  if(isext2){
    if(exec_ext2_mountpath(path, inner) < 0)
      goto bad;
    if(ext2_open_image(EXT2_IMAGE_PATH, &efs) < 0)
      goto bad;
    if((eip = ext2_namei(&efs, inner)) == 0)
      goto bad;
  } else {
    if((ip = namei(path)) == 0){
      end_op();
      return -1;
    }
    ilock(ip);
  }

  // Check ELF header
  if(isext2){
    if(ext2_readi(eip, 0, (uint64)&elf, 0, sizeof(elf)) != sizeof(elf))
      goto bad;
  } else {
    if(readi(ip, 0, (uint64)&elf, 0, sizeof(elf)) != sizeof(elf))
      goto bad;
  }

  if(elf.magic != ELF_MAGIC)
    goto bad;

  if((pagetable = proc_pagetable(p)) == 0)
    goto bad;

  // Load program into memory.
  for(i=0, off=elf.phoff; i<elf.phnum; i++, off+=sizeof(ph)){
    if(isext2){
      if(ext2_readi(eip, 0, (uint64)&ph, off, sizeof(ph)) != sizeof(ph))
        goto bad;
    } else {
      if(readi(ip, 0, (uint64)&ph, off, sizeof(ph)) != sizeof(ph))
        goto bad;
    }
    if(ph.type != ELF_PROG_LOAD)
      continue;
    if(ph.memsz < ph.filesz)
      goto bad;
    if(ph.vaddr + ph.memsz < ph.vaddr)
      goto bad;
    if(ph.vaddr % PGSIZE != 0)
      goto bad;
    uint64 sz1;
    if((sz1 = uvmalloc(pagetable, sz, ph.vaddr + ph.memsz, flags2perm(ph.flags))) == 0)
      goto bad;
    sz = sz1;
    if(isext2){
      if(loadseg_ext2(pagetable, ph.vaddr, eip, ph.off, ph.filesz) < 0)
        goto bad;
    } else if(loadseg(pagetable, ph.vaddr, ip, ph.off, ph.filesz) < 0){
      goto bad;
    }
  }
  if(isext2){
    ext2_iput(eip);
    ext2_close_image(&efs);
    eip = 0;
  } else {
    iunlockput(ip);
    ip = 0;
  }
  end_op();
  opactive = 0;

  p = myproc();
  uint64 oldsz = p->sz;

  // Allocate some pages at the next page boundary.
  // Make the first inaccessible as a stack guard.
  // Use the rest as the user stack.
  sz = PGROUNDUP(sz);
  uint64 sz1;
  if((sz1 = uvmalloc(pagetable, sz, sz + (USERSTACK+1)*PGSIZE, PTE_W)) == 0)
    goto bad;
  sz = sz1;
  uvmclear(pagetable, sz-(USERSTACK+1)*PGSIZE);
  sp = sz;
  stackbase = sp - USERSTACK*PGSIZE;

  // Push argument strings, prepare rest of stack in ustack.
  for(argc = 0; argv[argc]; argc++) {
    if(argc >= MAXARG)
      goto bad;
    sp -= strlen(argv[argc]) + 1;
    sp -= sp % 16; // riscv sp must be 16-byte aligned
    if(sp < stackbase)
      goto bad;
    if(copyout(pagetable, sp, argv[argc], strlen(argv[argc]) + 1) < 0)
      goto bad;
    ustack[argc] = sp;
  }
  ustack[argc] = 0;

  // push the array of argv[] pointers.
  sp -= (argc+1) * sizeof(uint64);
  sp -= sp % 16;
  if(sp < stackbase)
    goto bad;
  if(copyout(pagetable, sp, (char *)ustack, (argc+1)*sizeof(uint64)) < 0)
    goto bad;

  // arguments to user main(argc, argv)
  // argc is returned via the system call return
  // value, which goes in a0.
  p->trapframe->a1 = sp;

  // Save program name for debugging.
  for(last=s=path; *s; s++)
    if(*s == '/')
      last = s+1;
  safestrcpy(p->name, last, sizeof(p->name));
    
  // 到这里新的用户镜像已经准备完成，下面原子地切换到新页表。
  oldpagetable = p->pagetable;
  p->pagetable = pagetable;
  p->sz = sz;
  p->trapframe->epc = elf.entry;  // initial program counter = main
  p->trapframe->sp = sp; // initial stack pointer
  KDBG(DBG_PROC, "exec: pid=%d path=%s argc=%ld entry=0x%lx sp=0x%lx\n",
       p->pid, path, argc, elf.entry, sp);
  proc_freepagetable(oldpagetable, oldsz);

  return argc; // this ends up in a0, the first argument to main(argc, argv)

 bad:
  if(pagetable)
    proc_freepagetable(pagetable, sz);
  if(isext2){
    if(eip)
      ext2_iput(eip);
    if(efs.image)
      ext2_close_image(&efs);
  } else if(ip){
    iunlockput(ip);
  }
  if(opactive)
    end_op();
  return -1;
}

// Load a program segment into pagetable at virtual address va.
// va must be page-aligned
// and the pages from va to va+sz must already be mapped.
// Returns 0 on success, -1 on failure.
static int
loadseg(pagetable_t pagetable, uint64 va, struct inode *ip, uint offset, uint sz)
{
  uint i, n;
  uint64 pa;

  for(i = 0; i < sz; i += PGSIZE){
    pa = walkaddr(pagetable, va + i);
    if(pa == 0)
      panic("loadseg: address should exist");
    if(sz - i < PGSIZE)
      n = sz - i;
    else
      n = PGSIZE;
    if(readi(ip, 0, (uint64)pa, offset+i, n) != n)
      return -1;
  }
  
  return 0;
}

static int
loadseg_ext2(pagetable_t pagetable, uint64 va, struct ext2_inode_ref *ip, uint offset, uint sz)
{
  uint i, n;
  uint64 pa;

  for(i = 0; i < sz; i += PGSIZE){
    pa = walkaddr(pagetable, va + i);
    if(pa == 0)
      panic("loadseg_ext2: address should exist");
    if(sz - i < PGSIZE)
      n = sz - i;
    else
      n = PGSIZE;
    if(ext2_readi(ip, 0, (uint64)pa, offset+i, n) != n)
      return -1;
  }

  return 0;
}

static int
exec_ext2_mountpath(char *path, char *inner)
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
