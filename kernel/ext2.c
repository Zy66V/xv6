#include "types.h"
#include "param.h"
#include "spinlock.h"
#include "sleeplock.h"
#include "riscv.h"
#include "defs.h"
#include "fs.h"
#include "ext2.h"
#include "ext2fs.h"
#include "file.h"
#include "stat.h"

#define NEXT2INODE 32
#define NEXT2BUF   32

struct ext2_cache_entry {
  uint image_ino;
  uint blockno;
  uint ref;
  uint valid;
  uint dirty;
  uint prefetched;
  uint lastuse;
  struct sleeplock lock;
  uchar data[BSIZE];
};

struct {
  struct spinlock lock;
  struct ext2_inode_ref inode[NEXT2INODE];
} ext2icache;

static struct {
  struct spinlock lock;
  uint clock;
  struct ext2_cache_entry buf[NEXT2BUF];
  uint hits;
  uint misses;
  uint prefetches;
  uint prefetch_hits;
  uint delayed_writes;
  uint writebacks;
  uint syncs;
} ext2bcache;

static int
ext2_image_io(struct ext2_fs *fs, uint off, char *buf, uint n, int write)
{
  int cc;

  if(off + n < off)
    return -1;

  ilock(fs->image);
  if(write)
    cc = writei(fs->image, 0, (uint64)buf, off, n);
  else
    cc = readi(fs->image, 0, (uint64)buf, off, n);
  iunlock(fs->image);

  if(cc != n)
    return -1;
  return 0;
}

static struct ext2_cache_entry*
ext2_bget(struct ext2_fs *fs, uint blockno)
{
  struct ext2_cache_entry *e, *victim;

restart:
  acquire(&ext2bcache.lock);
  victim = 0;
  for(int i = 0; i < NEXT2BUF; i++){
    e = &ext2bcache.buf[i];
    if(e->valid && e->image_ino == fs->image_ino && e->blockno == blockno){
      e->ref++;
      e->lastuse = ++ext2bcache.clock;
      ext2bcache.hits++;
      if(e->prefetched){
        e->prefetched = 0;
        ext2bcache.prefetch_hits++;
      }
      release(&ext2bcache.lock);
      acquiresleep(&e->lock);
      if(e->image_ino != fs->image_ino || e->blockno != blockno){
        releasesleep(&e->lock);
        goto restart;
      }
      return e;
    }
    if(e->ref == 0 && e->dirty == 0 &&
       (victim == 0 || e->lastuse < victim->lastuse))
      victim = e;
  }

  if(victim == 0){
    release(&ext2bcache.lock);
    panic("ext2_bget: no clean cache");
  }

  victim->ref = 1;
  victim->valid = 0;
  victim->dirty = 0;
  victim->prefetched = 0;
  victim->image_ino = fs->image_ino;
  victim->blockno = blockno;
  victim->lastuse = ++ext2bcache.clock;
  ext2bcache.misses++;
  release(&ext2bcache.lock);

  acquiresleep(&victim->lock);
  if(victim->valid == 0){
    if(ext2_image_io(fs, blockno * BSIZE, (char *)victim->data, BSIZE, 0) < 0){
      releasesleep(&victim->lock);
      acquire(&ext2bcache.lock);
      victim->ref = 0;
      victim->valid = 0;
      victim->image_ino = 0;
      victim->blockno = 0;
      release(&ext2bcache.lock);
      return 0;
    }
    victim->valid = 1;
  }
  return victim;
}

static void
ext2_brelse(struct ext2_cache_entry *e)
{
  releasesleep(&e->lock);
  acquire(&ext2bcache.lock);
  if(e->ref < 1)
    panic("ext2_brelse");
  e->ref--;
  e->lastuse = ++ext2bcache.clock;
  release(&ext2bcache.lock);
}

static void
ext2_mark_dirty(struct ext2_cache_entry *e)
{
  if(e->dirty == 0){
    e->dirty = 1;
    acquire(&ext2bcache.lock);
    ext2bcache.delayed_writes++;
    release(&ext2bcache.lock);
  }
  e->prefetched = 0;
}

static void
ext2_prefetch(struct ext2_fs *fs, uint blockno)
{
  struct ext2_cache_entry *victim = 0;

  acquire(&ext2bcache.lock);
  for(int i = 0; i < NEXT2BUF; i++){
    struct ext2_cache_entry *e = &ext2bcache.buf[i];
    if(e->valid && e->image_ino == fs->image_ino && e->blockno == blockno){
      release(&ext2bcache.lock);
      return;
    }
    if(e->ref == 0 && e->dirty == 0 &&
       (victim == 0 || e->lastuse < victim->lastuse))
      victim = e;
  }

  if(victim == 0){
    release(&ext2bcache.lock);
    return;
  }

  victim->ref = 1;
  victim->valid = 0;
  victim->dirty = 0;
  victim->prefetched = 1;
  victim->image_ino = fs->image_ino;
  victim->blockno = blockno;
  victim->lastuse = ++ext2bcache.clock;
  ext2bcache.prefetches++;
  release(&ext2bcache.lock);

  acquiresleep(&victim->lock);
  if(ext2_image_io(fs, blockno * BSIZE, (char *)victim->data, BSIZE, 0) < 0){
    releasesleep(&victim->lock);
    acquire(&ext2bcache.lock);
    victim->ref = 0;
    victim->valid = 0;
    victim->prefetched = 0;
    victim->image_ino = 0;
    victim->blockno = 0;
    release(&ext2bcache.lock);
    return;
  }
  victim->valid = 1;
  releasesleep(&victim->lock);

  acquire(&ext2bcache.lock);
  victim->ref = 0;
  victim->lastuse = ++ext2bcache.clock;
  release(&ext2bcache.lock);
}

static int
ext2_read_dinode(struct ext2_fs *fs, uint inum, struct ext2_dinode *dip)
{
  struct ext2_group_desc gd;
  uint group_index, inode_index, byte_offset, disk_offset;

  if(inum == 0 || inum > fs->sb.s_inodes_count)
    return -1;

  group_index = (inum - 1) / fs->sb.s_inodes_per_group;
  inode_index = (inum - 1) % fs->sb.s_inodes_per_group;
  if(ext2_read_group_desc(fs, group_index, &gd) < 0)
    return -1;

  byte_offset = inode_index * fs->inode_size;
  disk_offset = gd.bg_inode_table * BSIZE + byte_offset;
  return ext2_image_io(fs, disk_offset, (char *)dip, sizeof(*dip), 0);
}

static int
ext2_write_dinode(struct ext2_fs *fs, uint inum, struct ext2_dinode *dip)
{
  struct ext2_group_desc gd;
  uint group_index, inode_index, byte_offset, disk_offset;

  if(inum == 0 || inum > fs->sb.s_inodes_count)
    return -1;

  group_index = (inum - 1) / fs->sb.s_inodes_per_group;
  inode_index = (inum - 1) % fs->sb.s_inodes_per_group;
  if(ext2_read_group_desc(fs, group_index, &gd) < 0)
    return -1;

  byte_offset = inode_index * fs->inode_size;
  disk_offset = gd.bg_inode_table * BSIZE + byte_offset;
  return ext2_image_io(fs, disk_offset, (char *)dip, sizeof(*dip), 1);
}

static char*
ext2skipelem(char *path, char *name)
{
  char *s;
  int len;

  while(*path == '/')
    path++;
  if(*path == 0)
    return 0;

  s = path;
  while(*path != '/' && *path != 0)
    path++;
  len = path - s;

  if(len > EXT2_NAME_LEN)
    len = EXT2_NAME_LEN;
  memmove(name, s, len);
  name[len] = 0;

  while(*path == '/')
    path++;
  return path;
}

static int
ext2_nameeq(const char *name, struct ext2_dirent_info *de)
{
  int len;

  len = strlen(name);
  if(len != de->name_len)
    return 0;
  return strncmp(name, de->name, de->name_len) == 0;
}

static void
ext2_iunlockput(struct ext2_inode_ref *ip)
{
  ext2_iunlock(ip);
  ext2_iput(ip);
}

static int
ext2_dir_next_locked(struct ext2_inode_ref *dir, uint *off, struct ext2_dirent_info *info)
{
  struct ext2_cache_entry *b;
  struct ext2_dir_entry *raw;
  uint dir_size, lbn, blockno, block_offset, name_len, next_off;

  if(!dir->valid || !EXT2_S_ISDIR(dir->din.i_mode))
    return -1;

  dir_size = dir->din.i_size;
  while(*off < dir_size){
    lbn = *off / BSIZE;
    blockno = ext2_bmap_readonly(dir, lbn);
    if(blockno == 0)
      return -1;
    if((b = ext2_bget(dir->fs, blockno)) == 0)
      return -1;

    block_offset = *off % BSIZE;
    if(block_offset + 8 > BSIZE){
      ext2_brelse(b);
      return -1;
    }
    raw = (struct ext2_dir_entry *)(b->data + block_offset);
    if(raw->rec_len < 8 || block_offset + raw->rec_len > BSIZE){
      ext2_brelse(b);
      return -1;
    }

    next_off = *off + raw->rec_len;
    if(raw->inode != 0){
      name_len = raw->name_len;
      if(name_len > EXT2_NAME_LEN)
        name_len = EXT2_NAME_LEN;
      if(name_len > raw->rec_len - 8)
        name_len = raw->rec_len - 8;

      memset(info, 0, sizeof(*info));
      info->inum = raw->inode;
      info->rec_len = raw->rec_len;
      info->name_len = name_len;
      info->file_type = raw->file_type;
      memmove(info->name, raw->name, name_len);
      info->name[name_len] = 0;
      ext2_brelse(b);
      *off = next_off;
      return 1;
    }
    ext2_brelse(b);
    *off = next_off;
  }
  return 0;
}

static struct ext2_inode_ref*
ext2_dir_lookup_locked(struct ext2_inode_ref *dp, char *name, uint *poff)
{
  struct ext2_dirent_info de;
  uint off = 0;

  if(!dp->valid || !EXT2_S_ISDIR(dp->din.i_mode))
    return 0;

  while(1){
    int r = ext2_dir_next_locked(dp, &off, &de);
    if(r <= 0)
      return 0;
    if(ext2_nameeq(name, &de)){
      if(poff)
        *poff = off - de.rec_len;
      return ext2_iget(dp->fs, de.inum);
    }
  }
}

static struct ext2_inode_ref*
ext2_namex(struct ext2_fs *fs, char *path, int parent, char *name)
{
  struct ext2_inode_ref *ip, *next;
  char elem[EXT2_NAME_LEN + 1];

  if(path == 0)
    return 0;

  ip = ext2_iget(fs, EXT2_ROOT_INO);
  if(ip == 0)
    return 0;

  while((path = ext2skipelem(path, elem)) != 0){
    if(ext2_ilock(ip) < 0){
      ext2_iput(ip);
      return 0;
    }
    if(!EXT2_S_ISDIR(ip->din.i_mode)){
      ext2_iunlockput(ip);
      return 0;
    }
    if(parent && *path == '\0'){
      if(name)
        safestrcpy(name, elem, EXT2_NAME_LEN + 1);
      ext2_iunlock(ip);
      return ip;
    }
    if((next = ext2_dir_lookup_locked(ip, elem, 0)) == 0){
      ext2_iunlockput(ip);
      return 0;
    }
    ext2_iunlockput(ip);
    ip = next;
  }

  if(parent){
    ext2_iput(ip);
    return 0;
  }
  return ip;
}

static int
ext2_sync_inodes(struct ext2_fs *fs)
{
  int flushed = 0;

  for(int i = 0; i < NEXT2INODE; i++){
    struct ext2_inode_ref *ip = &ext2icache.inode[i];

    acquire(&ext2icache.lock);
    if(ip->image_ino != fs->image_ino || ip->dirty == 0){
      release(&ext2icache.lock);
      continue;
    }
    ip->ref++;
    ip->fs = fs;
    release(&ext2icache.lock);

    acquiresleep(&ip->lock);
    if(ip->dirty && ext2_write_dinode(fs, ip->inum, &ip->din) == 0){
      ip->dirty = 0;
      flushed++;
    }
    releasesleep(&ip->lock);

    acquire(&ext2icache.lock);
    ip->ref--;
    if(ip->ref == 0)
      ip->fs = 0;
    release(&ext2icache.lock);
  }

  return flushed;
}

static int
ext2_sync_blocks(struct ext2_fs *fs)
{
  int flushed = 0;

  for(int i = 0; i < NEXT2BUF; i++){
    struct ext2_cache_entry *e = &ext2bcache.buf[i];

    acquire(&ext2bcache.lock);
    if(e->image_ino != fs->image_ino || e->dirty == 0){
      release(&ext2bcache.lock);
      continue;
    }
    e->ref++;
    release(&ext2bcache.lock);

    acquiresleep(&e->lock);
    if(e->dirty && ext2_image_io(fs, e->blockno * BSIZE, (char *)e->data, BSIZE, 1) == 0){
      e->dirty = 0;
      e->prefetched = 0;
      flushed++;
      acquire(&ext2bcache.lock);
      ext2bcache.writebacks++;
      release(&ext2bcache.lock);
    }
    releasesleep(&e->lock);

    acquire(&ext2bcache.lock);
    e->ref--;
    e->lastuse = ++ext2bcache.clock;
    release(&ext2bcache.lock);
  }

  return flushed;
}

void
ext2init(void)
{
  initlock(&ext2icache.lock, "ext2icache");
  initlock(&ext2bcache.lock, "ext2bcache");
  for(int i = 0; i < NEXT2INODE; i++)
    initsleeplock(&ext2icache.inode[i].lock, "ext2inode");
  for(int i = 0; i < NEXT2BUF; i++)
    initsleeplock(&ext2bcache.buf[i].lock, "ext2buf");
}

int
ext2_open_image(char *path, struct ext2_fs *fs)
{
  struct inode *img;
  struct ext2_super_block sb;

  memset(fs, 0, sizeof(*fs));
  if((img = namei(path)) == 0)
    return -1;

  ilock(img);
  if(img->type != T_FILE){
    iunlockput(img);
    return -1;
  }
  iunlock(img);

  fs->image = img;
  fs->image_ino = img->inum;
  if(ext2_read_super(fs, &sb) < 0){
    ext2_close_image(fs);
    return -1;
  }

  fs->sb = sb;
  fs->block_size = BSIZE;
  fs->inode_size = sb.s_inode_size ? sb.s_inode_size : 128;
  fs->group_desc_start = sb.s_first_data_block + 1;
  fs->groups_count = (sb.s_blocks_count - sb.s_first_data_block + sb.s_blocks_per_group - 1)
                   / sb.s_blocks_per_group;
  return 0;
}

void
ext2_close_image(struct ext2_fs *fs)
{
  if(fs->image){
    iput(fs->image);
    fs->image = 0;
  }
}

int
ext2_read_super(struct ext2_fs *fs, struct ext2_super_block *sb)
{
  if(ext2_image_io(fs, EXT2_SUPERBLOCK_OFFSET, (char *)sb, sizeof(*sb), 0) < 0)
    return -1;
  if(sb->s_magic != EXT2_SUPER_MAGIC)
    return -1;
  if(sb->s_log_block_size != 0)
    return -1;
  if(sb->s_inode_size != 0 && sb->s_inode_size < sizeof(struct ext2_dinode))
    return -1;
  return 0;
}

int
ext2_read_group_desc(struct ext2_fs *fs, uint index, struct ext2_group_desc *gd)
{
  uint offset;

  if(index >= fs->groups_count)
    return -1;
  offset = fs->group_desc_start * BSIZE + index * sizeof(*gd);
  return ext2_image_io(fs, offset, (char *)gd, sizeof(*gd), 0);
}

struct ext2_inode_ref*
ext2_iget(struct ext2_fs *fs, uint inum)
{
  struct ext2_inode_ref *empty = 0;

  acquire(&ext2icache.lock);
  for(int i = 0; i < NEXT2INODE; i++){
    struct ext2_inode_ref *ip = &ext2icache.inode[i];
    if(ip->image_ino == fs->image_ino && ip->inum == inum &&
       (ip->ref > 0 || ip->valid || ip->dirty)){
      ip->ref++;
      ip->fs = fs;
      release(&ext2icache.lock);
      return ip;
    }
    if(empty == 0 && ip->ref == 0 && ip->dirty == 0)
      empty = ip;
  }

  if(empty == 0){
    release(&ext2icache.lock);
    panic("ext2_iget: no inodes");
  }

  empty->ref = 1;
  empty->valid = 0;
  empty->dirty = 0;
  empty->last_read_valid = 0;
  empty->inum = inum;
  empty->image_ino = fs->image_ino;
  empty->fs = fs;
  release(&ext2icache.lock);
  return empty;
}

int
ext2_ilock(struct ext2_inode_ref *ip)
{
  acquiresleep(&ip->lock);
  if(ip->valid == 0){
    if(ext2_read_dinode(ip->fs, ip->inum, &ip->din) < 0){
      releasesleep(&ip->lock);
      return -1;
    }
    ip->valid = 1;
  }
  return 0;
}

void
ext2_iunlock(struct ext2_inode_ref *ip)
{
  releasesleep(&ip->lock);
}

void
ext2_iput(struct ext2_inode_ref *ip)
{
  acquire(&ext2icache.lock);
  if(ip->ref < 1)
    panic("ext2_iput");
  ip->ref--;
  if(ip->ref == 0)
    ip->fs = 0;
  release(&ext2icache.lock);
}

uint
ext2_bmap_readonly(struct ext2_inode_ref *ip, uint lbn)
{
  struct ext2_cache_entry *b;
  uint *a, blockno;

  if(lbn < EXT2_NDIR_BLOCKS)
    return ip->din.i_block[lbn];

  lbn -= EXT2_NDIR_BLOCKS;
  if(lbn >= NINDIRECT || ip->din.i_block[EXT2_IND_BLOCK] == 0)
    return 0;
  b = ext2_bget(ip->fs, ip->din.i_block[EXT2_IND_BLOCK]);
  if(b == 0)
    return 0;
  a = (uint *)b->data;
  blockno = a[lbn];
  ext2_brelse(b);
  return blockno;
}

int
ext2_dir_next(struct ext2_inode_ref *dir, uint *off, struct ext2_dirent_info *info)
{
  int r;

  if(ext2_ilock(dir) < 0)
    return -1;
  r = ext2_dir_next_locked(dir, off, info);
  ext2_iunlock(dir);
  return r;
}

struct ext2_inode_ref*
ext2_dir_lookup(struct ext2_inode_ref *dp, char *name, uint *poff)
{
  struct ext2_inode_ref *ip;

  if(ext2_ilock(dp) < 0)
    return 0;
  ip = ext2_dir_lookup_locked(dp, name, poff);
  ext2_iunlock(dp);
  return ip;
}

struct ext2_inode_ref*
ext2_namei(struct ext2_fs *fs, char *path)
{
  char name[EXT2_NAME_LEN + 1];
  return ext2_namex(fs, path, 0, name);
}

struct ext2_inode_ref*
ext2_nameiparent(struct ext2_fs *fs, char *path, char *name)
{
  return ext2_namex(fs, path, 1, name);
}

int
ext2_readi(struct ext2_inode_ref *ip, int user_dst, uint64 dst, uint off, uint n)
{
  struct ext2_cache_entry *b;
  uint tot, m, lbn, nextbn, blockno, blockoff;

  if(ext2_ilock(ip) < 0)
    return -1;
  if(off > ip->din.i_size){
    ext2_iunlock(ip);
    return 0;
  }
  if(off + n < off)
    goto bad;
  if(off + n > ip->din.i_size)
    n = ip->din.i_size - off;

  for(tot = 0; tot < n; tot += m, off += m, dst += m){
    lbn = off / BSIZE;
    blockno = ext2_bmap_readonly(ip, lbn);
    if(blockno == 0)
      break;
    if((b = ext2_bget(ip->fs, blockno)) == 0)
      goto bad;

    blockoff = off % BSIZE;
    m = n - tot;
    if(m > BSIZE - blockoff)
      m = BSIZE - blockoff;
    if(either_copyout(user_dst, dst, (char *)b->data + blockoff, m) < 0){
      ext2_brelse(b);
      goto bad;
    }
    ext2_brelse(b);

    if(ip->last_read_valid && lbn == ip->last_read_lbn + 1){
      nextbn = ext2_bmap_readonly(ip, lbn + 1);
      if(nextbn != 0)
        ext2_prefetch(ip->fs, nextbn);
    }
    ip->last_read_lbn = lbn;
    ip->last_read_valid = 1;
  }

  ext2_iunlock(ip);
  return tot;

bad:
  ext2_iunlock(ip);
  return -1;
}

int
ext2_writei(struct ext2_inode_ref *ip, int user_src, uint64 src, uint off, uint n)
{
  struct ext2_cache_entry *b;
  uint tot, m, lbn, blockno, blockoff, endoff;

  if(ext2_ilock(ip) < 0)
    return -1;
  if(!EXT2_S_ISREG(ip->din.i_mode))
    goto bad;
  if(off + n < off)
    goto bad;

  for(tot = 0; tot < n; tot += m, off += m, src += m){
    lbn = off / BSIZE;
    blockno = ext2_bmap_readonly(ip, lbn);
    if(blockno == 0)
      break;
    if((b = ext2_bget(ip->fs, blockno)) == 0)
      goto bad;

    blockoff = off % BSIZE;
    m = n - tot;
    if(m > BSIZE - blockoff)
      m = BSIZE - blockoff;
    if(either_copyin((char *)b->data + blockoff, user_src, src, m) < 0){
      ext2_brelse(b);
      goto bad;
    }
    ext2_mark_dirty(b);
    ext2_brelse(b);
  }

  endoff = off;
  if(endoff > ip->din.i_size){
    ip->din.i_size = endoff;
    ip->dirty = 1;
  }
  ext2_iunlock(ip);
  return tot;

bad:
  ext2_iunlock(ip);
  return -1;
}

int
ext2_sync(struct ext2_fs *fs)
{
  int flushed;

  flushed = ext2_sync_blocks(fs);
  flushed += ext2_sync_inodes(fs);
  acquire(&ext2bcache.lock);
  ext2bcache.syncs++;
  release(&ext2bcache.lock);
  return flushed;
}

void
ext2_cache_info(struct ext2cacheinfo *st)
{
  memset(st, 0, sizeof(*st));

  acquire(&ext2bcache.lock);
  st->hits = ext2bcache.hits;
  st->misses = ext2bcache.misses;
  st->prefetches = ext2bcache.prefetches;
  st->prefetch_hits = ext2bcache.prefetch_hits;
  st->delayed_writes = ext2bcache.delayed_writes;
  st->writebacks = ext2bcache.writebacks;
  st->syncs = ext2bcache.syncs;
  for(int i = 0; i < NEXT2BUF; i++){
    if(ext2bcache.buf[i].dirty)
      st->dirty_blocks++;
  }
  release(&ext2bcache.lock);

  acquire(&ext2icache.lock);
  for(int i = 0; i < NEXT2INODE; i++){
    if(ext2icache.inode[i].dirty)
      st->dirty_inodes++;
  }
  release(&ext2icache.lock);
}

void
ext2_stati(struct ext2_inode_ref *ip, struct ext2stat *st)
{
  if(ext2_ilock(ip) < 0){
    memset(st, 0, sizeof(*st));
    return;
  }
  st->inum = ip->inum;
  st->mode = ip->din.i_mode;
  st->nlink = ip->din.i_links_count;
  st->size = ip->din.i_size;
  st->file_type = EXT2_FT_UNKNOWN;
  if(EXT2_S_ISDIR(ip->din.i_mode))
    st->file_type = EXT2_FT_DIR;
  else if(EXT2_S_ISREG(ip->din.i_mode))
    st->file_type = EXT2_FT_REG_FILE;
  ext2_iunlock(ip);
}

int
ext2_readdir(struct ext2_inode_ref *dp, struct ext2dirent *ents, int maxent)
{
  struct ext2_dirent_info de;
  uint off = 0;
  int n = 0;

  if(maxent <= 0)
    return -1;
  if(ext2_ilock(dp) < 0)
    return -1;
  if(!EXT2_S_ISDIR(dp->din.i_mode)){
    ext2_iunlock(dp);
    return -1;
  }

  while(n < maxent){
    int r = ext2_dir_next_locked(dp, &off, &de);
    if(r <= 0)
      break;
    memset(&ents[n], 0, sizeof(ents[n]));
    ents[n].inum = de.inum;
    ents[n].file_type = de.file_type;
    memmove(ents[n].name, de.name, de.name_len);
    ents[n].name[de.name_len] = 0;
    n++;
  }

  ext2_iunlock(dp);
  return n;
}
