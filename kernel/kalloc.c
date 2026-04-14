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
  struct run *freelist;
} kmem;

void
kinit()
{
  initlock(&kmem.lock, "kmem");
  freerange(end, (void*)PHYSTOP);
}

void
freerange(void *pa_start, void *pa_end)
{
  char *p;
  p = (char*)PGROUNDUP((uint64)pa_start);
  for(; p + PGSIZE <= (char*)pa_end; p += PGSIZE)
    kfree(p);
}

// Free the page of physical memory pointed at by pa,
// which normally should have been returned by a
// call to kalloc().  (The exception is when
// initializing the allocator; see kinit above.)
void
kfree(void *pa)
{
  struct run *r;

  if(((uint64)pa % PGSIZE) != 0 || (char*)pa < end || (uint64)pa >= PHYSTOP)
    panic("kfree");

  // Fill with junk to catch dangling refs.
  memset(pa, 1, PGSIZE);

  r = (struct run*)pa;

  acquire(&kmem.lock);
  r->next = kmem.freelist;
  kmem.freelist = r;
  release(&kmem.lock);
}

// Allocate one 4096-byte page of physical memory.
// Returns a pointer that the kernel can use.
// Returns 0 if the memory cannot be allocated.
void *
kalloc(void)
{
  struct run *r;

  acquire(&kmem.lock);
  r = kmem.freelist;
  if(r)
    kmem.freelist = r->next;
  release(&kmem.lock);

  if(r)
    memset((char*)r, 5, PGSIZE); // fill with junk
  return (void*)r;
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
