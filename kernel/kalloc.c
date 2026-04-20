// Physical memory allocator, for user processes,
// kernel stacks, page-table pages,
// and pipe buffers. Allocates whole 4096-byte pages.

#include "types.h"
#include "param.h"
#include "memlayout.h"
#include "spinlock.h"
#include "riscv.h"
#include "defs.h"

void freerange(void *pa_start, void *pa_end);

extern char end[]; // first address after kernel.
                   // defined by kernel.ld.

struct run {
  struct run *next;
};

struct {
  struct spinlock lock;
#ifndef LAB_LOCK
  struct run *freelist;
#endif
  int refcnt[(PHYSTOP - KERNBASE) / PGSIZE];
} kmem;

#ifdef LAB_LOCK
struct {
  struct spinlock lock;
  struct run *freelist;
} kmem_cpu[NCPU];
#endif

static int
pa2idx(void *pa)
{
  return ((uint64)pa - KERNBASE) / PGSIZE;
}

#ifdef LAB_LOCK
static int
kcpu(void)
{
  int id;

  push_off();
  id = cpuid();
  pop_off();
  return id;
}

static void
kfree_to_cpu(void *pa, int cpu)
{
  struct run *r = (struct run*)pa;

  acquire(&kmem_cpu[cpu].lock);
  r->next = kmem_cpu[cpu].freelist;
  kmem_cpu[cpu].freelist = r;
  release(&kmem_cpu[cpu].lock);
}
#endif

void
kinit()
{
#ifdef LAB_LOCK
  initlock(&kmem.lock, "pageref");
  for(int i = 0; i < NCPU; i++){
    initlock(&kmem_cpu[i].lock, "kmem");
    kmem_cpu[i].freelist = 0;
  }
#else
  initlock(&kmem.lock, "kmem");
  kmem.freelist = 0;
#endif
  freerange(end, (void*)PHYSTOP);
}

void
freerange(void *pa_start, void *pa_end)
{
  char *p;
#ifdef LAB_LOCK
  int cpu = 0;
#endif

  p = (char*)PGROUNDUP((uint64)pa_start);
  for(; p + PGSIZE <= (char*)pa_end; p += PGSIZE){
#ifdef LAB_LOCK
    // lock lab 采用按 CPU 均匀铺开空闲页，减少启动后所有 hart 争抢同一条 freelist。
    kmem.refcnt[pa2idx(p)] = 0;
    memset(p, 1, PGSIZE);
    kfree_to_cpu(p, cpu);
    cpu = (cpu + 1) % NCPU;
#else
    // 其他阶段保持原有引用计数语义：初始化时先标成 1，再统一走 kfree()。
    kmem.refcnt[pa2idx(p)] = 1;
    kfree(p);
#endif
  }
}

// Free the page of physical memory pointed at by pa,
// which normally should have been returned by a
// call to kalloc().  (The exception is when
// initializing the allocator; see kinit above.)
void
kfree(void *pa)
{
  struct run *r;
  int idx;

  if(((uint64)pa % PGSIZE) != 0 || (char*)pa < end || (uint64)pa >= PHYSTOP)
    panic("kfree");

  idx = pa2idx(pa);

  acquire(&kmem.lock);
  if(kmem.refcnt[idx] < 1)
    panic("kfree ref");
  kmem.refcnt[idx]--;
  if(kmem.refcnt[idx] > 0){
    release(&kmem.lock);
    return;
  }
  release(&kmem.lock);

  memset(pa, 1, PGSIZE);
  r = (struct run*)pa;

#ifdef LAB_LOCK
  kfree_to_cpu(r, kcpu());
#else
  acquire(&kmem.lock);
  r->next = kmem.freelist;
  kmem.freelist = r;
  release(&kmem.lock);
#endif
}

// Allocate one 4096-byte page of physical memory.
// Returns a pointer that the kernel can use.
// Returns 0 if the memory cannot be allocated.
void *
kalloc(void)
{
  struct run *r = 0;

#ifdef LAB_LOCK
  int id = kcpu();

  acquire(&kmem_cpu[id].lock);
  r = kmem_cpu[id].freelist;
  if(r)
    kmem_cpu[id].freelist = r->next;
  release(&kmem_cpu[id].lock);

  if(r == 0){
    for(int i = 1; i < NCPU; i++){
      int other = (id + i) % NCPU;
      struct run *stolen = 0;

      acquire(&kmem_cpu[other].lock);
      stolen = kmem_cpu[other].freelist;
      kmem_cpu[other].freelist = 0;
      release(&kmem_cpu[other].lock);

      if(stolen){
        acquire(&kmem_cpu[id].lock);
        kmem_cpu[id].freelist = stolen;
        r = kmem_cpu[id].freelist;
        kmem_cpu[id].freelist = r->next;
        release(&kmem_cpu[id].lock);
        break;
      }
    }
  }

  if(r){
    acquire(&kmem.lock);
    kmem.refcnt[pa2idx(r)] = 1;
    release(&kmem.lock);
  }
#else
  acquire(&kmem.lock);
  r = kmem.freelist;
  if(r){
    kmem.freelist = r->next;
    kmem.refcnt[pa2idx(r)] = 1;
  }
  release(&kmem.lock);
#endif

  if(r)
    memset((char*)r, 5, PGSIZE);
  return (void*)r;
}

void
kaddref(void *pa)
{
  acquire(&kmem.lock);
  kmem.refcnt[pa2idx(pa)]++;
  release(&kmem.lock);
}

int
kgetref(void *pa)
{
  int ref;

  acquire(&kmem.lock);
  ref = kmem.refcnt[pa2idx(pa)];
  release(&kmem.lock);
  return ref;
}

#ifdef LAB_PGTBL
void
superfree(void *pa)
{
  if(((uint64)pa % SUPERPGSIZE) != 0 || (char*)pa < end || (uint64)pa >= PHYSTOP)
    panic("superfree");

  memset(pa, 1, SUPERPGSIZE);

  acquire(&kmem.lock);
  for(uint64 p = (uint64)pa; p < (uint64)pa + SUPERPGSIZE; p += PGSIZE){
    struct run *r = (struct run*)p;
    kmem.refcnt[pa2idx((void*)p)] = 0;
    r->next = kmem.freelist;
    kmem.freelist = r;
  }
  release(&kmem.lock);
}

void *
superalloc(void)
{
  struct run *prev, *cur, *tail;
  uint64 low;
  int count;

  acquire(&kmem.lock);
  prev = 0;
  cur = kmem.freelist;
  while(cur){
    tail = cur;
    count = 1;
    while(count < SUPERPGSIZE / PGSIZE &&
          tail->next &&
          (uint64)tail - (uint64)tail->next == PGSIZE){
      tail = tail->next;
      count++;
    }

    if(count == SUPERPGSIZE / PGSIZE){
      low = (uint64)tail;
      if((low % SUPERPGSIZE) == 0){
        if(prev)
          prev->next = tail->next;
        else
          kmem.freelist = tail->next;
        for(uint64 p = low; p < low + SUPERPGSIZE; p += PGSIZE)
          kmem.refcnt[pa2idx((void*)p)] = 1;
        release(&kmem.lock);
        memset((void*)low, 5, SUPERPGSIZE);
        return (void*)low;
      }
    }

    prev = cur;
    cur = cur->next;
  }
  release(&kmem.lock);
  return 0;
}
#endif
