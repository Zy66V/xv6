// Buffer cache.
//
// 这一版在保持 xv6 原有 bread/bwrite/brelse 语义的前提下，
// 把单一大锁改成“分桶锁 + 串行淘汰锁”的结构，减少并发读写热点。
// 同时预留 bread_ext/bwrite_ext 和统计/钩子接口，供后续 ext2 缓冲层复用。

#include "types.h"
#include "param.h"
#include "spinlock.h"
#include "sleeplock.h"
#include "riscv.h"
#include "defs.h"
#include "fs.h"
#include "buf.h"

#define NBUCKET 13

struct bcache_bucket {
  struct spinlock lock;
  struct buf head;
};

struct {
  struct spinlock evict_lock;
  struct bcache_bucket bucket[NBUCKET];
  struct buf buf[NBUF];
} bcache;

static struct {
  uint hits;
  uint misses;
  uint recycles;
  uint prefetch_hook_calls;
  uint delayed_write_hook_calls;
} bcache_stats;

static inline int
bhash(uint blockno)
{
  return blockno % NBUCKET;
}

static void
bucket_insert_head(struct bcache_bucket *bk, struct buf *b)
{
  b->next = bk->head.next;
  b->prev = &bk->head;
  bk->head.next->prev = b;
  bk->head.next = b;
}

static void
bucket_remove(struct buf *b)
{
  b->next->prev = b->prev;
  b->prev->next = b->next;
}

static void
bcache_prefetch_hook(uint dev, uint blockno)
{
  (void)dev;
  (void)blockno;
  __sync_fetch_and_add(&bcache_stats.prefetch_hook_calls, 1);
}

static void
bcache_delayed_write_hook(struct buf *b)
{
  (void)b;
  __sync_fetch_and_add(&bcache_stats.delayed_write_hook_calls, 1);
}

void
binit(void)
{
  struct buf *b;

  initlock(&bcache.evict_lock, "bcache.evict");
  for(int i = 0; i < NBUCKET; i++){
    initlock(&bcache.bucket[i].lock, "bcache.bucket");
    bcache.bucket[i].head.prev = &bcache.bucket[i].head;
    bcache.bucket[i].head.next = &bcache.bucket[i].head;
  }

  for(int i = 0; i < NBUF; i++){
    b = &bcache.buf[i];
    initsleeplock(&b->lock, "buffer");
    bucket_insert_head(&bcache.bucket[i % NBUCKET], b);
  }
}

// Look through buffer cache for block on device dev.
// If not found, allocate a buffer.
// In either case, return locked buffer.
static struct buf*
bget(uint dev, uint blockno)
{
  struct buf *b;
  int h = bhash(blockno);
  struct bcache_bucket *bk = &bcache.bucket[h];

  acquire(&bk->lock);
  for(b = bk->head.next; b != &bk->head; b = b->next){
    if(b->dev == dev && b->blockno == blockno){
      b->refcnt++;
      release(&bk->lock);
      __sync_fetch_and_add(&bcache_stats.hits, 1);
      acquiresleep(&b->lock);
      return b;
    }
  }
  release(&bk->lock);

  __sync_fetch_and_add(&bcache_stats.misses, 1);
  acquire(&bcache.evict_lock);
  acquire(&bk->lock);

  // miss 路径拿到淘汰锁后再查一次，避免并发 miss 产生重复缓存项。
  for(b = bk->head.next; b != &bk->head; b = b->next){
    if(b->dev == dev && b->blockno == blockno){
      b->refcnt++;
      release(&bk->lock);
      release(&bcache.evict_lock);
      __sync_fetch_and_add(&bcache_stats.hits, 1);
      acquiresleep(&b->lock);
      return b;
    }
  }

  for(int i = 0; i < NBUCKET; i++){
    struct bcache_bucket *from = &bcache.bucket[i];

    if(from != bk)
      acquire(&from->lock);
    for(b = from->head.next; b != &from->head; b = b->next){
      if(b->refcnt == 0){
        if(from != bk){
          bucket_remove(b);
          release(&from->lock);
          bucket_insert_head(bk, b);
        }
        b->dev = dev;
        b->blockno = blockno;
        b->valid = 0;
        b->refcnt = 1;
        release(&bk->lock);
        release(&bcache.evict_lock);
        __sync_fetch_and_add(&bcache_stats.recycles, 1);
        acquiresleep(&b->lock);
        return b;
      }
    }
    if(from != bk)
      release(&from->lock);
  }

  release(&bk->lock);
  release(&bcache.evict_lock);
  panic("bget: no buffers");
}

// Return a locked buf with the contents of the indicated block.
struct buf*
bread(uint dev, uint blockno)
{
  struct buf *b;

  b = bget(dev, blockno);
  if(!b->valid) {
    virtio_disk_rw(b, 0);
    b->valid = 1;
  }
  return b;
}

// ext2 过渡期的包装层，当前行为与 bread 一致，只预留统计与钩子接入点。
struct buf*
bread_ext(uint dev, uint blockno)
{
  struct buf *b = bread(dev, blockno);

  bcache_prefetch_hook(dev, blockno + 1);
  return b;
}

// Write b's contents to disk.  Must be locked.
void
bwrite(struct buf *b)
{
  if(!holdingsleep(&b->lock))
    panic("bwrite");
  virtio_disk_rw(b, 1);
}

void
bwrite_ext(struct buf *b)
{
  bcache_delayed_write_hook(b);
  bwrite(b);
}

void
brelse(struct buf *b)
{
  struct bcache_bucket *bk;

  if(!holdingsleep(&b->lock))
    panic("brelse");

  releasesleep(&b->lock);

  bk = &bcache.bucket[bhash(b->blockno)];
  acquire(&bk->lock);
  b->refcnt--;
  release(&bk->lock);
}

void
bpin(struct buf *b)
{
  struct bcache_bucket *bk = &bcache.bucket[bhash(b->blockno)];

  acquire(&bk->lock);
  b->refcnt++;
  release(&bk->lock);
}

void
bunpin(struct buf *b)
{
  struct bcache_bucket *bk = &bcache.bucket[bhash(b->blockno)];

  acquire(&bk->lock);
  b->refcnt--;
  release(&bk->lock);
}

uint
bcache_hit_count(void)
{
  return __sync_fetch_and_add(&bcache_stats.hits, 0);
}

uint
bcache_miss_count(void)
{
  return __sync_fetch_and_add(&bcache_stats.misses, 0);
}

uint
bcache_recycle_count(void)
{
  return __sync_fetch_and_add(&bcache_stats.recycles, 0);
}

uint
bcache_prefetch_hook_count(void)
{
  return __sync_fetch_and_add(&bcache_stats.prefetch_hook_calls, 0);
}

uint
bcache_delayed_write_hook_count(void)
{
  return __sync_fetch_and_add(&bcache_stats.delayed_write_hook_calls, 0);
}
