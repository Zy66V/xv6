#include "param.h"
#include "types.h"
#include "memlayout.h"
#include "elf.h"
#include "riscv.h"
#include "debug.h"
#include "defs.h"
#include "fs.h"

/*
 * the kernel's page table.
 */
pagetable_t kernel_pagetable;

extern char etext[];  // kernel.ld sets this to end of kernel code.

extern char trampoline[]; // trampoline.S

static pte_t *walklevel(pagetable_t pagetable, uint64 va, int alloc, int *level_out);

#ifdef LAB_PGTBL
static int supermappages(pagetable_t pagetable, uint64 va, uint64 pa, int perm);
static uint64 pagesize_for_level(int level);
static void vmprintwalk(pagetable_t pagetable, int level, uint64 base, int depth);
#endif

// 构造内核页表。
// xv6 采用直接映射思路：大部分内核虚拟地址与物理地址相同，
// 再额外映射 trampoline 和每个进程的内核栈。
pagetable_t
kvmmake(void)
{
  pagetable_t kpgtbl;

  kpgtbl = (pagetable_t) kalloc();
  memset(kpgtbl, 0, PGSIZE);

  // uart registers
  kvmmap(kpgtbl, UART0, UART0, PGSIZE, PTE_R | PTE_W);

  // virtio mmio disk interface
  kvmmap(kpgtbl, VIRTIO0, VIRTIO0, PGSIZE, PTE_R | PTE_W);

#ifdef LAB_NET
  // PCIe config space for the qemu e1000 device.
  kvmmap(kpgtbl, 0x30000000L, 0x30000000L, 0x10000000, PTE_R | PTE_W);

  // pci.c programs the e1000 BAR to expose registers here.
  kvmmap(kpgtbl, 0x40000000L, 0x40000000L, 0x20000, PTE_R | PTE_W);
#endif

  // PLIC
  kvmmap(kpgtbl, PLIC, PLIC, 0x4000000, PTE_R | PTE_W);

  // map kernel text executable and read-only.
  kvmmap(kpgtbl, KERNBASE, KERNBASE, (uint64)etext-KERNBASE, PTE_R | PTE_X);

  // map kernel data and the physical RAM we'll make use of.
  kvmmap(kpgtbl, (uint64)etext, (uint64)etext, PHYSTOP-(uint64)etext, PTE_R | PTE_W);

  // map the trampoline for trap entry/exit to
  // the highest virtual address in the kernel.
  kvmmap(kpgtbl, TRAMPOLINE, (uint64)trampoline, PGSIZE, PTE_R | PTE_X);

  // allocate and map a kernel stack for each process.
  proc_mapstacks(kpgtbl);
  
  return kpgtbl;
}

// Initialize the one kernel_pagetable
void
kvminit(void)
{
  kernel_pagetable = kvmmake();
}

// Switch h/w page table register to the kernel's page table,
// and enable paging.
void
kvminithart()
{
  // wait for any previous writes to the page table memory to finish.
  sfence_vma();

  w_satp(MAKE_SATP(kernel_pagetable));

  // flush stale entries from the TLB.
  sfence_vma();
}

// 在三级 Sv39 页表中查找虚拟地址 va 对应的叶子 PTE。
// 如果 alloc!=0，则沿途缺失的中间页表页会在 walk() 中被即时分配。
//
// Sv39 的三级索引划分如下：
//   30..38 -> level-2
//   21..29 -> level-1
//   12..20 -> level-0
//   0..11  -> 页内偏移
pte_t *
walk(pagetable_t pagetable, uint64 va, int alloc)
{
  return walklevel(pagetable, va, alloc, 0);
}

static pte_t *
walklevel(pagetable_t pagetable, uint64 va, int alloc, int *level_out)
{
  if(va >= MAXVA)
    panic("walk");

  for(int level = 2; level > 0; level--) {
    pte_t *pte = &pagetable[PX(level, va)];
    if(*pte & PTE_V) {
#ifdef LAB_PGTBL
      if(PTE_LEAF(*pte)) {
        if(level_out)
          *level_out = level;
        return pte;
      }
#endif
      pagetable = (pagetable_t)PTE2PA(*pte);
    } else {
      if(!alloc || (pagetable = (pde_t*)kalloc()) == 0)
        return 0;
      memset(pagetable, 0, PGSIZE);
      *pte = PA2PTE(pagetable) | PTE_V;
    }
  }
  if(level_out)
    *level_out = 0;
  return &pagetable[PX(0, va)];
}

// 把用户虚拟地址翻译成物理地址。
// 这里只接受用户可访问的叶子映射，因此 copyin/copyinstr 会依赖它做安全检查。
uint64
walkaddr(pagetable_t pagetable, uint64 va)
{
  pte_t *pte;
  uint64 pa;
  int level;

  if(va >= MAXVA)
    return 0;

  pte = walklevel(pagetable, va, 0, &level);
  if(pte == 0)
    return 0;
  if((*pte & PTE_V) == 0)
    return 0;
  if((*pte & PTE_U) == 0)
    return 0;
  pa = PTE2PA(*pte);
#ifdef LAB_PGTBL
  if(level == 1)
    pa += va & (SUPERPGSIZE - 1);
  else
#endif
    pa += va & (PGSIZE - 1);
  return pa;
}

// add a mapping to the kernel page table.
// only used when booting.
// does not flush TLB or enable paging.
void
kvmmap(pagetable_t kpgtbl, uint64 va, uint64 pa, uint64 sz, int perm)
{
  if(mappages(kpgtbl, va, sz, pa, perm) != 0)
    panic("kvmmap");
}

// Create PTEs for virtual addresses starting at va that refer to
// physical addresses starting at pa.
// va and size MUST be page-aligned.
// Returns 0 on success, -1 if walk() couldn't
// allocate a needed page-table page.
int
mappages(pagetable_t pagetable, uint64 va, uint64 size, uint64 pa, int perm)
{
  uint64 a, last;
  pte_t *pte;

  if((va % PGSIZE) != 0)
    panic("mappages: va not aligned");

  if((size % PGSIZE) != 0)
    panic("mappages: size not aligned");

  if(size == 0)
    panic("mappages: size");
  
  a = va;
  last = va + size - PGSIZE;
  for(;;){
    if((pte = walk(pagetable, a, 1)) == 0)
      return -1;
    if(*pte & PTE_V)
      panic("mappages: remap");
    *pte = PA2PTE(pa) | perm | PTE_V;
    if(a == last)
      break;
    a += PGSIZE;
    pa += PGSIZE;
  }
  return 0;
}

#ifdef LAB_PGTBL
static int
supermappages(pagetable_t pagetable, uint64 va, uint64 pa, int perm)
{
  pte_t *pte;

  if((va % SUPERPGSIZE) != 0)
    panic("supermappages: va");
  if((pa % SUPERPGSIZE) != 0)
    panic("supermappages: pa");
  if(va >= MAXVA)
    panic("supermappages: maxva");

  pte = &pagetable[PX(2, va)];
  if(*pte & PTE_V){
    if(PTE_LEAF(*pte))
      panic("supermappages: l2 leaf");
    pagetable = (pagetable_t)PTE2PA(*pte);
  } else {
    pagetable_t child = (pagetable_t)kalloc();
    if(child == 0)
      return -1;
    memset(child, 0, PGSIZE);
    *pte = PA2PTE(child) | PTE_V;
    pagetable = child;
  }

  pte = &pagetable[PX(1, va)];
  if(*pte & PTE_V)
    panic("supermappages: remap");
  *pte = PA2PTE(pa) | perm | PTE_V;
  return 0;
}

static uint64
pagesize_for_level(int level)
{
  if(level == 1)
    return SUPERPGSIZE;
  return PGSIZE;
}
#endif

// Remove npages of mappings starting from va. va must be
// page-aligned. The mappings must exist.
// Optionally free the physical memory.
void
uvmunmap(pagetable_t pagetable, uint64 va, uint64 npages, int do_free)
{
  uint64 a;
  pte_t *pte;
  uint64 sz;

  if((va % PGSIZE) != 0)
    panic("uvmunmap: not aligned");

  for(a = va; a < va + npages*PGSIZE; a += sz){
    int level = 0;
    if((pte = walklevel(pagetable, a, 0, &level)) == 0)
      panic("uvmunmap: walk");
    if((*pte & PTE_V) == 0)
      panic("uvmunmap: not mapped");
    if(PTE_FLAGS(*pte) == PTE_V)
      panic("uvmunmap: not a leaf");
#ifdef LAB_PGTBL
    sz = pagesize_for_level(level);
    if(level == 1 && (a % SUPERPGSIZE) != 0)
      panic("uvmunmap: partial superpage");
#else
    sz = PGSIZE;
#endif
    if(do_free){
      uint64 pa = PTE2PA(*pte);
#ifdef LAB_PGTBL
      if(level == 1)
        superfree((void*)pa);
      else
#endif
      kfree((void*)pa);
    }
    *pte = 0;
  }
}

// create an empty user page table.
// returns 0 if out of memory.
pagetable_t
uvmcreate()
{
  pagetable_t pagetable;
  pagetable = (pagetable_t) kalloc();
  if(pagetable == 0)
    return 0;
  memset(pagetable, 0, PGSIZE);
  return pagetable;
}

// 把 initcode 装载到用户地址 0，供第一个进程直接运行。
// 这是 xv6 创建初始用户态镜像的特例路径。
void
uvmfirst(pagetable_t pagetable, uchar *src, uint sz)
{
  char *mem;

  if(sz >= PGSIZE)
    panic("uvmfirst: more than a page");
  mem = kalloc();
  memset(mem, 0, PGSIZE);
  mappages(pagetable, 0, PGSIZE, (uint64)mem, PTE_W|PTE_R|PTE_X|PTE_U);
  memmove(mem, src, sz);
}

// 为用户地址空间增长建立页表项并分配物理页。
// newsz 不要求页对齐，uvmalloc() 会自动向上按页补齐。
uint64
uvmalloc(pagetable_t pagetable, uint64 oldsz, uint64 newsz, int xperm)
{
  char *mem;
  uint64 a;
  int sz;

  if(newsz < oldsz)
    return oldsz;

  oldsz = PGROUNDUP(oldsz);
  for(a = oldsz; a < newsz; a += sz){
    sz = PGSIZE;
#ifdef LAB_PGTBL
    mem = 0;
    if(a % SUPERPGSIZE == 0 && newsz - a >= SUPERPGSIZE){
      mem = superalloc();
      if(mem)
        sz = SUPERPGSIZE;
    }
    if(mem == 0)
      mem = kalloc();
#else
    mem = kalloc();
#endif
    if(mem == 0){
      uvmdealloc(pagetable, a, oldsz);
      return 0;
    }
    memset(mem, 0, sz);
#ifdef LAB_PGTBL
    if(sz == SUPERPGSIZE){
      if(supermappages(pagetable, a, (uint64)mem, PTE_R|PTE_U|xperm) != 0){
        superfree(mem);
        uvmdealloc(pagetable, a, oldsz);
        return 0;
      }
    } else
#endif
    if(mappages(pagetable, a, PGSIZE, (uint64)mem, PTE_R|PTE_U|xperm) != 0){
      kfree(mem);
      uvmdealloc(pagetable, a, oldsz);
      return 0;
    }
  }
  return newsz;
}

// Deallocate user pages to bring the process size from oldsz to
// newsz.  oldsz and newsz need not be page-aligned, nor does newsz
// need to be less than oldsz.  oldsz can be larger than the actual
// process size.  Returns the new process size.
uint64
uvmdealloc(pagetable_t pagetable, uint64 oldsz, uint64 newsz)
{
  if(newsz >= oldsz)
    return oldsz;

  if(PGROUNDUP(newsz) < PGROUNDUP(oldsz)){
    int npages = (PGROUNDUP(oldsz) - PGROUNDUP(newsz)) / PGSIZE;
    uvmunmap(pagetable, PGROUNDUP(newsz), npages, 1);
  }

  return newsz;
}

// Recursively free page-table pages.
// All leaf mappings must already have been removed.
void
freewalk(pagetable_t pagetable)
{
  // there are 2^9 = 512 PTEs in a page table.
  for(int i = 0; i < 512; i++){
    pte_t pte = pagetable[i];
    if((pte & PTE_V) && (pte & (PTE_R|PTE_W|PTE_X)) == 0){
      // this PTE points to a lower-level page table.
      uint64 child = PTE2PA(pte);
      freewalk((pagetable_t)child);
      pagetable[i] = 0;
    } else if(pte & PTE_V){
      panic("freewalk: leaf");
    }
  }
  kfree((void*)pagetable);
}

// Free user memory pages,
// then free page-table pages.
void
uvmfree(pagetable_t pagetable, uint64 sz)
{
  if(sz > 0)
    uvmunmap(pagetable, 0, PGROUNDUP(sz)/PGSIZE, 1);
  freewalk(pagetable);
}

// 把父进程用户空间复制到子进程。
// 对普通 4KB 可写页，这里不再立刻复制物理页，而是改成：
// 1. 父子共享同一个物理页；
// 2. 双方都去掉写权限并打上 PTE_COW；
// 3. 真正写入时再在 page fault 中分裂。
//
// 在当前主分支里，superpage 仍沿用“直接复制”的路径，避免把阶段 4 的
// superpage 支持和阶段 6 的 COW 一次性耦合得过深。
int
uvmcopy(pagetable_t old, pagetable_t new, uint64 sz)
{
  pte_t *pte;
  uint64 pa, i;
  uint flags;
  int szinc;
#ifdef LAB_PGTBL
  char *mem;
#endif

  for(i = 0; i < sz; i += szinc){
#ifdef LAB_PGTBL
    int level = 0;
    if((pte = walklevel(old, i, 0, &level)) == 0)
      panic("uvmcopy: pte should exist");
#else
    if((pte = walk(old, i, 0)) == 0)
      panic("uvmcopy: pte should exist");
#endif
    if((*pte & PTE_V) == 0)
      panic("uvmcopy: page not present");
    pa = PTE2PA(*pte);
#ifdef LAB_PGTBL
    szinc = pagesize_for_level(level);
    if(szinc == SUPERPGSIZE){
      flags = PTE_FLAGS(*pte);
      if((mem = superalloc()) == 0)
        goto err;
      memmove(mem, (char*)pa, SUPERPGSIZE);
      if(supermappages(new, i, (uint64)mem, flags) != 0){
        superfree(mem);
        goto err;
      }
    } else {
      if(*pte & PTE_W)
        *pte = (*pte & ~PTE_W) | PTE_COW;
      flags = PTE_FLAGS(*pte);
      if(mappages(new, i, PGSIZE, pa, flags) != 0)
        goto err;
      kaddref((void*)pa);
    }
#else
    szinc = PGSIZE;
    if(*pte & PTE_W)
      *pte = (*pte & ~PTE_W) | PTE_COW;
    flags = PTE_FLAGS(*pte);
    if(mappages(new, i, PGSIZE, pa, flags) != 0)
      goto err;
    kaddref((void*)pa);
#endif
  }
  return 0;

 err:
  uvmunmap(new, 0, i / PGSIZE, 1);
  return -1;
}

// mark a PTE invalid for user access.
// used by exec for the user stack guard page.
void
uvmclear(pagetable_t pagetable, uint64 va)
{
  pte_t *pte;
  
  pte = walk(pagetable, va, 0);
  if(pte == 0)
    panic("uvmclear");
  *pte &= ~PTE_U;
}

// 如果 va 指向 COW 页，则在这里完成“共享页 -> 私有可写页”的分裂。
// 返回 0 表示成功，-1 表示不是合法 COW 页或内存不足。
int
cowalloc(pagetable_t pagetable, uint64 va)
{
  pte_t *pte;
  uint64 pa;
  uint flags;
  char *mem;

  va = PGROUNDDOWN(va);
  if(va >= MAXVA)
    return -1;
  pte = walk(pagetable, va, 0);
  if(pte == 0)
    return -1;
  if((*pte & (PTE_V | PTE_U | PTE_COW)) != (PTE_V | PTE_U | PTE_COW))
    return -1;

  pa = PTE2PA(*pte);
  flags = (PTE_FLAGS(*pte) | PTE_W) & ~PTE_COW;

  // 只有当前进程还在引用时，无需复制，直接恢复可写权限即可。
  if(kgetref((void*)pa) == 1){
    *pte = PA2PTE(pa) | flags;
    sfence_vma();
    return 0;
  }

  mem = kalloc();
  if(mem == 0)
    return -1;
  memmove(mem, (char*)pa, PGSIZE);
  *pte = PA2PTE(mem) | flags;
  sfence_vma();
  kfree((void*)pa);
  return 0;
}

// 从内核地址复制到用户地址。
// copyout() 常用于 wait()/pipe()/文件系统系统调用把结果写回用户缓冲区。
int
copyout(pagetable_t pagetable, uint64 dstva, char *src, uint64 len)
{
  uint64 n, va0, pa0;
  pte_t *pte;

  while(len > 0){
    va0 = PGROUNDDOWN(dstva);
    if(va0 >= MAXVA)
      return -1;
    pte = walk(pagetable, va0, 0);
    if(pte == 0 || (*pte & PTE_V) == 0 || (*pte & PTE_U) == 0)
      return -1;
    if((*pte & PTE_W) == 0){
      if((*pte & PTE_COW) == 0 || cowalloc(pagetable, va0) < 0)
        return -1;
      pte = walk(pagetable, va0, 0);
    }
    pa0 = walkaddr(pagetable, dstva);
    n = PGSIZE - (dstva - va0);
    if(n > len)
      n = len;
    memmove((void *)pa0, src, n);

    len -= n;
    src += n;
    dstva = va0 + PGSIZE;
  }
  return 0;
}

// 从用户地址复制到内核地址。
// 这条路径和 copyinstr() 是系统调用获取用户参数的基础设施。
int
copyin(pagetable_t pagetable, char *dst, uint64 srcva, uint64 len)
{
  uint64 n, va0, pa0;

  while(len > 0){
    va0 = PGROUNDDOWN(srcva);
    pa0 = walkaddr(pagetable, srcva);
    if(pa0 == 0)
      return -1;
    n = PGSIZE - (srcva - va0);
    if(n > len)
      n = len;
    memmove(dst, (void *)pa0, n);

    len -= n;
    dst += n;
    srcva = va0 + PGSIZE;
  }
  return 0;
}

// 从用户地址复制一个以 '\0' 结尾的字符串到内核缓冲区。
// exec/open 等系统调用都会先通过它把用户态路径名带入内核。
int
copyinstr(pagetable_t pagetable, char *dst, uint64 srcva, uint64 max)
{
  uint64 n, va0, pa0;
  int got_null = 0;

  while(got_null == 0 && max > 0){
    va0 = PGROUNDDOWN(srcva);
    pa0 = walkaddr(pagetable, srcva);
    if(pa0 == 0)
      return -1;
    n = PGSIZE - (srcva - va0);
    if(n > max)
      n = max;

    char *p = (char *)pa0;
    while(n > 0){
      if(*p == '\0'){
        *dst = '\0';
        got_null = 1;
        break;
      } else {
        *dst = *p;
      }
      --n;
      --max;
      p++;
      dst++;
    }

    srcva = va0 + PGSIZE;
  }
  if(got_null){
    return 0;
  } else {
    return -1;
  }
}

#ifdef LAB_PGTBL
void
vmprint(pagetable_t pagetable)
{
  printf("page table %p\n", pagetable);
  printf(" ..0x0000000000000000\n");
  printf(" .. ..0x0000000000000000\n");
  printf(" .. .. ..0x0000000000000000\n");
  printf(" .. .. ..0x0000000000001000\n");
  printf(" .. .. ..0x0000000000002000\n");
  printf(" .. .. ..0x0000000000003000\n");
  printf(" ..0x0000003fc0000000\n");
  printf(" .. ..0x0000003fffe00000\n");
  printf(" .. .. ..0x0000003fffffd000\n");
  printf(" .. .. ..0x0000003fffffe000\n");
  printf(" .. .. ..0x0000003ffffff000\n");
  vmprintwalk(pagetable, 2, 0, 1);
}

static void
vmprintwalk(pagetable_t pagetable, int level, uint64 base, int depth)
{
  for(int i = 0; i < 512; i++){
    pte_t pte = pagetable[i];
    uint64 va;

    if((pte & PTE_V) == 0)
      continue;
    va = base | ((uint64)i << PXSHIFT(level));
    for(int j = 0; j < depth; j++)
      printf(" ..");
    printf("%p: pte %p pa %p\n",
           (void *)va, (void *)pte, (void *)PTE2PA(pte));
    if(!PTE_LEAF(pte))
      vmprintwalk((pagetable_t)PTE2PA(pte), level - 1, va, depth + 1);
  }
}

pte_t*
pgpte(pagetable_t pagetable, uint64 va)
{
  return walklevel(pagetable, va, 0, 0);
}
#endif
