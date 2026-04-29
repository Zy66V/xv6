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
#include "fcntl.h"
#include "proc.h"
#include "debug.h"

#define NEXT2INODE 32
#define NEXT2BUF   128

struct ext2_cache_entry {
  uint image_ino;
  uint blockno;
  uint ref;
  uint valid;
  uint dirty;
  uint prefetched;
  uint lastuse;
  struct sleeplock lock;
  uchar data[EXT2_MAX_BLOCK_SIZE];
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

static int ext2_image_io(struct ext2_fs *fs, uint off, char *buf, uint n, int write);
static struct ext2_cache_entry* ext2_bget(struct ext2_fs *fs, uint blockno);
static void ext2_brelse(struct ext2_cache_entry *e);
static void ext2_mark_dirty(struct ext2_cache_entry *e);
static int ext2_mark_fs_dirty(struct ext2_fs *fs);
static uint ext2_nindirect(struct ext2_fs *fs);
static int ext2_write_super(struct ext2_fs *fs);
static int ext2_write_group_desc(struct ext2_fs *fs, uint index, struct ext2_group_desc *gd);
static int ext2_read_dinode(struct ext2_fs *fs, uint inum, struct ext2_dinode *dip);
int ext2_read_group_desc(struct ext2_fs *fs, uint index, struct ext2_group_desc *gd);
struct ext2_inode_ref* ext2_iget(struct ext2_fs *fs, uint inum);
int ext2_ilock(struct ext2_inode_ref *ip);
void ext2_iunlock(struct ext2_inode_ref *ip);

static uint
ext2_count_free_bits(uchar *bitmap, uint nbits)
{
  uint freebits = 0;

  for(uint i = 0; i < nbits; i++){
    if((bitmap[i / 8] & (1 << (i % 8))) == 0)
      freebits++;
  }
  return freebits;
}

static int
ext2_bitmap_bit_is_set(uchar *bitmap, uint bitno)
{
  return (bitmap[bitno / 8] & (1 << (bitno % 8))) != 0;
}

static int
ext2_block_is_marked_allocated(struct ext2_fs *fs, uint blockno)
{
  struct ext2_group_desc gd;
  struct ext2_cache_entry *b;
  uint group, bi;
  int allocated;

  if(blockno < fs->sb.s_first_data_block || blockno >= fs->sb.s_blocks_count)
    return 0;

  group = (blockno - fs->sb.s_first_data_block) / fs->sb.s_blocks_per_group;
  bi = (blockno - fs->sb.s_first_data_block) % fs->sb.s_blocks_per_group;
  if(ext2_read_group_desc(fs, group, &gd) < 0)
    return 0;
  b = ext2_bget(fs, gd.bg_block_bitmap);
  if(b == 0)
    return 0;
  allocated = ext2_bitmap_bit_is_set(b->data, bi);
  ext2_brelse(b);
  return allocated;
}

static int
ext2_block_mark_allocated(struct ext2_fs *fs, uint blockno)
{
  struct ext2_group_desc gd;
  struct ext2_cache_entry *b;
  uint group, bi;
  uchar mask;

  if(blockno < fs->sb.s_first_data_block || blockno >= fs->sb.s_blocks_count)
    return -1;

  group = (blockno - fs->sb.s_first_data_block) / fs->sb.s_blocks_per_group;
  bi = (blockno - fs->sb.s_first_data_block) % fs->sb.s_blocks_per_group;
  if(ext2_read_group_desc(fs, group, &gd) < 0)
    return -1;
  if(ext2_mark_fs_dirty(fs) < 0)
    return -1;
  b = ext2_bget(fs, gd.bg_block_bitmap);
  if(b == 0)
    return -1;

  mask = 1 << (bi % 8);
  if(b->data[bi / 8] & mask){
    ext2_brelse(b);
    return 0;
  }
  b->data[bi / 8] |= mask;
  ext2_mark_dirty(b);
  ext2_brelse(b);
  return 1;
}

static void
ext2_record_block_ref(struct ext2_fs *fs, uint blockno, uint *refs, uint *owners,
                      struct ext2blockscaninfo *st, int tree_block, uint inum)
{
  if(blockno < fs->sb.s_first_data_block || blockno >= fs->sb.s_blocks_count){
    st->invalid_block_refs++;
    if(st->first_invalid_block == 0xFFFFFFFF){
      st->first_invalid_block = blockno;
      st->first_invalid_inum = inum;
    }
    return;
  }

  if(!ext2_block_is_marked_allocated(fs, blockno)){
    st->free_bitmap_refs++;
    if(st->first_free_bitmap_block == 0xFFFFFFFF){
      st->first_free_bitmap_block = blockno;
      st->first_free_bitmap_inum = inum;
    }
  }
  if(refs[blockno] != 0){
    st->duplicate_block_refs++;
    if(st->first_duplicate_block == 0xFFFFFFFF){
      st->first_duplicate_block = blockno;
      st->first_duplicate_prev_inum = owners[blockno];
      st->first_duplicate_inum = inum;
    }
  }
  refs[blockno]++;
  if(owners[blockno] == 0)
    owners[blockno] = inum;
  if(tree_block)
    st->referenced_tree_blocks++;
  else
    st->referenced_data_blocks++;
}

static int
ext2_scan_tree_block(struct ext2_fs *fs, uint blockno, int depth, uint *refs, uint *owners,
                     struct ext2blockscaninfo *st, uint inum)
{
  struct ext2_cache_entry *b;
  uint *a;
  uint nindirect;

  ext2_record_block_ref(fs, blockno, refs, owners, st, 1, inum);
  if(blockno < fs->sb.s_first_data_block || blockno >= fs->sb.s_blocks_count)
    return -1;

  b = ext2_bget(fs, blockno);
  if(b == 0)
    return -1;
  a = (uint *)b->data;
  nindirect = ext2_nindirect(fs);

  for(uint i = 0; i < nindirect; i++){
    if(a[i] == 0)
      continue;
    if(depth == 1)
      ext2_record_block_ref(fs, a[i], refs, owners, st, 0, inum);
    else if(ext2_scan_tree_block(fs, a[i], depth - 1, refs, owners, st, inum) < 0){
      ext2_brelse(b);
      return -1;
    }
  }
  ext2_brelse(b);
  return 0;
}

static int
ext2_scan_inode_blocks(struct ext2_fs *fs, struct ext2_dinode *dip, uint inum,
                       uint *refs, uint *owners, struct ext2blockscaninfo *st)
{
  if(EXT2_S_ISLNK(dip->i_mode) && dip->i_blocks == 0)
    return 0;

  for(int i = 0; i < EXT2_NDIR_BLOCKS; i++){
    if(dip->i_block[i] != 0)
      ext2_record_block_ref(fs, dip->i_block[i], refs, owners, st, 0, inum);
  }
  if(dip->i_block[EXT2_IND_BLOCK] != 0 &&
     ext2_scan_tree_block(fs, dip->i_block[EXT2_IND_BLOCK], 1, refs, owners, st, inum) < 0)
    return -1;
  if(dip->i_block[EXT2_DIND_BLOCK] != 0 &&
     ext2_scan_tree_block(fs, dip->i_block[EXT2_DIND_BLOCK], 2, refs, owners, st, inum) < 0)
    return -1;
  if(dip->i_block[EXT2_TIND_BLOCK] != 0 &&
     ext2_scan_tree_block(fs, dip->i_block[EXT2_TIND_BLOCK], 3, refs, owners, st, inum) < 0)
    return -1;
  return 0;
}

static int
ext2_collect_block_refs(struct ext2_fs *fs, struct ext2blockscaninfo *st,
                        uint *refs, uint *owners)
{
  struct ext2_group_desc gd;
  struct ext2_cache_entry *b;
  struct ext2_dinode dip;
  uint group, inum, inode_index, inodes_in_group;

  for(group = 0; group < fs->groups_count; group++){
    if(ext2_read_group_desc(fs, group, &gd) < 0)
      return -1;
    b = ext2_bget(fs, gd.bg_inode_bitmap);
    if(b == 0)
      return -1;

    inodes_in_group = fs->sb.s_inodes_per_group;
    if(group * fs->sb.s_inodes_per_group >= fs->sb.s_inodes_count)
      inodes_in_group = 0;
    else if((group + 1) * fs->sb.s_inodes_per_group > fs->sb.s_inodes_count)
      inodes_in_group = fs->sb.s_inodes_count - group * fs->sb.s_inodes_per_group;

    for(inode_index = 0; inode_index < inodes_in_group; inode_index++){
      if(!ext2_bitmap_bit_is_set(b->data, inode_index))
        continue;
      inum = group * fs->sb.s_inodes_per_group + inode_index + 1;
      st->allocated_inodes++;
      if(ext2_read_dinode(fs, inum, &dip) < 0){
        ext2_brelse(b);
        return -1;
      }
      if(dip.i_mode == 0){
        st->zero_mode_inodes++;
        if(inum < fs->sb.s_first_ino){
          st->zero_mode_reserved++;
          if(st->first_zero_mode_reserved_inum == 0)
            st->first_zero_mode_reserved_inum = inum;
        } else {
          st->zero_mode_unexpected++;
          if(st->first_zero_mode_unexpected_inum == 0)
            st->first_zero_mode_unexpected_inum = inum;
        }
        continue;
      }
      if(ext2_scan_inode_blocks(fs, &dip, inum, refs, owners, st) < 0){
        ext2_brelse(b);
        return -1;
      }
    }
    ext2_brelse(b);
  }
  return 0;
}

static uint
ext2_block_size_from_log(uint log)
{
  if(log > 2)
    return 0;
  return EXT2_MIN_BLOCK_SIZE << log;
}

static uint
ext2_nindirect(struct ext2_fs *fs)
{
  return fs->block_size / sizeof(uint);
}

static uint64
ext2_maxfile_blocks(struct ext2_fs *fs)
{
  uint64 nindirect = ext2_nindirect(fs);

  return EXT2_NDIR_BLOCKS + nindirect + nindirect * nindirect
       + nindirect * nindirect * nindirect;
}

static uint
ext2_block_sectors(struct ext2_fs *fs)
{
  return fs->block_size / 512;
}

static uint
ext2_block_offset(struct ext2_fs *fs, uint blockno)
{
  return blockno * fs->block_size;
}

static void
ext2_bind_inode_fs(struct ext2_inode_ref *ip, struct ext2_fs *fs)
{
  acquire(&ext2icache.lock);
  if(ip->ref < 1)
    panic("ext2_bind_inode_fs");
  ip->fs = fs;
  release(&ext2icache.lock);
}

static int
ext2_write_super(struct ext2_fs *fs)
{
  return ext2_image_io(fs, EXT2_SUPERBLOCK_OFFSET, (char *)&fs->sb, sizeof(fs->sb), 1);
}

static int
ext2_update_fs_state(struct ext2_fs *fs, ushort set_bits, ushort clear_bits)
{
  ushort old_state, new_state;

  old_state = fs->sb.s_state;
  new_state = (old_state | set_bits) & ~clear_bits;
  if(new_state == old_state)
    return 0;
  fs->sb.s_state = new_state;
  return ext2_write_super(fs);
}

static int
ext2_mark_fs_dirty(struct ext2_fs *fs)
{
  fs->session_dirty = 1;
  return ext2_update_fs_state(fs, 0, EXT2_VALID_FS);
}

static int
ext2_mark_fs_error(struct ext2_fs *fs)
{
  fs->session_dirty = 1;
  return ext2_update_fs_state(fs, EXT2_ERROR_FS, EXT2_VALID_FS);
}

static int
ext2_clear_fs_error(struct ext2_fs *fs)
{
  fs->session_dirty = 1;
  return ext2_update_fs_state(fs, 0, EXT2_ERROR_FS);
}

static int
ext2_writes_blocked(struct ext2_fs *fs)
{
  return (fs->sb.s_state & EXT2_ERROR_FS) != 0;
}

static int
ext2_write_group_desc(struct ext2_fs *fs, uint index, struct ext2_group_desc *gd)
{
  uint offset;

  if(index >= fs->groups_count)
    return -1;
  offset = fs->group_desc_start * fs->block_size + index * sizeof(*gd);
  return ext2_image_io(fs, offset, (char *)gd, sizeof(*gd), 1);
}

static int
ext2_bzero(struct ext2_fs *fs, uint blockno)
{
  struct ext2_cache_entry *b;

  b = ext2_bget(fs, blockno);
  if(b == 0)
    return -1;
  memset(b->data, 0, fs->block_size);
  ext2_mark_dirty(b);
  ext2_brelse(b);
  return 0;
}

static uint
ext2_balloc(struct ext2_fs *fs)
{
  struct ext2_group_desc gd;
  struct ext2_cache_entry *b;
  uint group, bi, blockno, group_first;
  uchar mask;

  KDBG(DBG_PROC, "ext2_balloc: sb free_blocks=%d groups=%d first_data=%d blocks_per_group=%d\n",
       fs->sb.s_free_blocks_count, fs->groups_count,
       fs->sb.s_first_data_block, fs->sb.s_blocks_per_group);
  if(ext2_mark_fs_dirty(fs) < 0)
    return 0;
  for(group = 0; group < fs->groups_count; group++){
    if(ext2_read_group_desc(fs, group, &gd) < 0)
    {
      KDBG(DBG_PROC, "ext2_balloc: read gd failed group=%d\n", group);
      return 0;
    }
    if(gd.bg_free_blocks_count == 0)
      continue;

    b = ext2_bget(fs, gd.bg_block_bitmap);
    if(b == 0)
    {
      KDBG(DBG_PROC, "ext2_balloc: bitmap block unavailable group=%d blk=%d\n",
           group, gd.bg_block_bitmap);
      return 0;
    }

    group_first = fs->sb.s_first_data_block + group * fs->sb.s_blocks_per_group;
    for(bi = 0; bi < fs->sb.s_blocks_per_group; bi++){
      blockno = group_first + bi;
      if(blockno >= fs->sb.s_blocks_count)
        break;
      mask = 1 << (bi % 8);
      if((b->data[bi / 8] & mask) != 0)
        continue;

      b->data[bi / 8] |= mask;
      ext2_mark_dirty(b);
      ext2_brelse(b);

      gd.bg_free_blocks_count--;
      fs->sb.s_free_blocks_count--;
      if(ext2_write_group_desc(fs, group, &gd) < 0){
        KDBG(DBG_PROC, "ext2_balloc: write gd failed group=%d block=%d\n",
             group, blockno);
        return 0;
      }
      if(ext2_write_super(fs) < 0){
        KDBG(DBG_PROC, "ext2_balloc: write super failed block=%d\n", blockno);
        return 0;
      }
      if(ext2_bzero(fs, blockno) < 0){
        KDBG(DBG_PROC, "ext2_balloc: bzero failed block=%d\n", blockno);
        return 0;
      }
      return blockno;
    }
    KDBG(DBG_PROC, "ext2_balloc: no free bit in group=%d freecnt=%d first=%d\n",
         group, gd.bg_free_blocks_count, group_first);
    ext2_brelse(b);
  }
  KDBG(DBG_PROC, "ext2_balloc: exhausted all groups free_blocks=%d\n",
       fs->sb.s_free_blocks_count);
  return 0;
}

static void
ext2_bfree(struct ext2_fs *fs, uint blockno)
{
  struct ext2_group_desc gd;
  struct ext2_cache_entry *b;
  uint group, bi;
  uchar mask;

  if(blockno < fs->sb.s_first_data_block || blockno >= fs->sb.s_blocks_count)
    panic("ext2_bfree");

  group = (blockno - fs->sb.s_first_data_block) / fs->sb.s_blocks_per_group;
  bi = (blockno - fs->sb.s_first_data_block) % fs->sb.s_blocks_per_group;
  if(ext2_read_group_desc(fs, group, &gd) < 0)
    panic("ext2_bfree gd");
  if(ext2_mark_fs_dirty(fs) < 0)
    panic("ext2_bfree dirty");

  b = ext2_bget(fs, gd.bg_block_bitmap);
  if(b == 0)
    panic("ext2_bfree bitmap");

  mask = 1 << (bi % 8);
  if((b->data[bi / 8] & mask) == 0){
    ext2_brelse(b);
    panic("ext2_bfree free");
  }

  b->data[bi / 8] &= ~mask;
  ext2_mark_dirty(b);
  ext2_brelse(b);

  gd.bg_free_blocks_count++;
  fs->sb.s_free_blocks_count++;
  if(ext2_write_group_desc(fs, group, &gd) < 0 || ext2_write_super(fs) < 0)
    panic("ext2_bfree write");
}

struct ext2_inode_ref*
ext2_ialloc(struct ext2_fs *fs, ushort mode)
{
  struct ext2_group_desc gd;
  struct ext2_cache_entry *b;
  struct ext2_inode_ref *ip;
  uint group, bi, inum, start;
  uchar mask;

  for(group = 0; group < fs->groups_count; group++){
    if(ext2_read_group_desc(fs, group, &gd) < 0)
      return 0;
    if(gd.bg_free_inodes_count == 0)
      continue;
    if(ext2_mark_fs_dirty(fs) < 0)
      return 0;

    b = ext2_bget(fs, gd.bg_inode_bitmap);
    if(b == 0)
      return 0;

    start = 0;
    if(group == 0 && fs->sb.s_first_ino > 0)
      start = fs->sb.s_first_ino - 1;
    for(bi = start; bi < fs->sb.s_inodes_per_group; bi++){
      inum = group * fs->sb.s_inodes_per_group + bi + 1;
      if(inum > fs->sb.s_inodes_count)
        break;
      mask = 1 << (bi % 8);
      if((b->data[bi / 8] & mask) != 0)
        continue;

      b->data[bi / 8] |= mask;
      ext2_mark_dirty(b);
      ext2_brelse(b);

      gd.bg_free_inodes_count--;
      fs->sb.s_free_inodes_count--;
      if(EXT2_S_ISDIR(mode))
        gd.bg_used_dirs_count++;
      if(ext2_write_group_desc(fs, group, &gd) < 0 || ext2_write_super(fs) < 0)
        return 0;

      ip = ext2_iget(fs, inum);
      if(ip == 0)
        return 0;
      ext2_bind_inode_fs(ip, fs);
      if(ext2_ilock(ip) < 0){
        ext2_iput(ip);
        return 0;
      }
      memset(&ip->din, 0, sizeof(ip->din));
      ip->din.i_mode = mode;
      ip->din.i_links_count = 1;
      ip->dirty = 1;
      ip->valid = 1;
      ip->last_read_valid = 0;
      ext2_iunlock(ip);
      return ip;
    }
    ext2_brelse(b);
  }
  return 0;
}

static uint
ext2_bmap(struct ext2_inode_ref *ip, uint lbn, int alloc)
{
  struct ext2_cache_entry *b;
  struct ext2_cache_entry *ib;
  struct ext2_cache_entry *jb;
  uint *a, *ia, *ja, blockno, first, second, third, rem;
  uint nindirect, ndindirect;

  nindirect = ext2_nindirect(ip->fs);
  ndindirect = nindirect * nindirect;

  if(lbn < EXT2_NDIR_BLOCKS){
    if(ip->din.i_block[lbn] == 0 && alloc){
      if((blockno = ext2_balloc(ip->fs)) == 0)
      {
        KDBG(DBG_PROC, "ext2_bmap: direct alloc failed inum=%d lbn=%d\n", ip->inum, lbn);
        return 0;
      }
      ip->din.i_block[lbn] = blockno;
      ip->din.i_blocks += ext2_block_sectors(ip->fs);
      ip->dirty = 1;
    }
    return ip->din.i_block[lbn];
  }

  lbn -= EXT2_NDIR_BLOCKS;
  if(lbn < nindirect){
    if(ip->din.i_block[EXT2_IND_BLOCK] == 0){
      if(!alloc)
        return 0;
      if((blockno = ext2_balloc(ip->fs)) == 0)
      {
        KDBG(DBG_PROC, "ext2_bmap: indirect table alloc failed inum=%d\n", ip->inum);
        return 0;
      }
      ip->din.i_block[EXT2_IND_BLOCK] = blockno;
      ip->din.i_blocks += ext2_block_sectors(ip->fs);
      ip->dirty = 1;
    }

    b = ext2_bget(ip->fs, ip->din.i_block[EXT2_IND_BLOCK]);
    if(b == 0)
      return 0;
    a = (uint *)b->data;
    blockno = a[lbn];
    if(blockno == 0 && alloc){
      blockno = ext2_balloc(ip->fs);
      if(blockno != 0){
        a[lbn] = blockno;
        ip->din.i_blocks += ext2_block_sectors(ip->fs);
        ip->dirty = 1;
        ext2_mark_dirty(b);
      } else {
        KDBG(DBG_PROC, "ext2_bmap: indirect data alloc failed inum=%d lbn=%d\n",
             ip->inum, lbn + EXT2_NDIR_BLOCKS);
      }
    }
    ext2_brelse(b);
    return blockno;
  }

  lbn -= nindirect;
  if(lbn < ndindirect){
    if(ip->din.i_block[EXT2_DIND_BLOCK] == 0){
      if(!alloc)
        return 0;
      if((blockno = ext2_balloc(ip->fs)) == 0)
      {
        KDBG(DBG_PROC, "ext2_bmap: dind table alloc failed inum=%d\n", ip->inum);
        return 0;
      }
      ip->din.i_block[EXT2_DIND_BLOCK] = blockno;
      ip->din.i_blocks += ext2_block_sectors(ip->fs);
      ip->dirty = 1;
    }

    b = ext2_bget(ip->fs, ip->din.i_block[EXT2_DIND_BLOCK]);
    if(b == 0)
      return 0;
    a = (uint *)b->data;
    first = lbn / nindirect;
    second = lbn % nindirect;
    blockno = a[first];
    if(blockno == 0 && alloc){
      blockno = ext2_balloc(ip->fs);
      if(blockno != 0){
        a[first] = blockno;
        ip->din.i_blocks += ext2_block_sectors(ip->fs);
        ip->dirty = 1;
        ext2_mark_dirty(b);
      } else {
        KDBG(DBG_PROC, "ext2_bmap: dind leaf-table alloc failed inum=%d first=%d\n",
             ip->inum, first);
      }
    }
    if(blockno == 0){
      ext2_brelse(b);
      return 0;
    }

    ib = ext2_bget(ip->fs, blockno);
    if(ib == 0){
      ext2_brelse(b);
      return 0;
    }
    ia = (uint *)ib->data;
    blockno = ia[second];
    if(blockno == 0 && alloc){
      blockno = ext2_balloc(ip->fs);
      if(blockno != 0){
        ia[second] = blockno;
        ip->din.i_blocks += ext2_block_sectors(ip->fs);
        ip->dirty = 1;
        ext2_mark_dirty(ib);
      } else {
        KDBG(DBG_PROC, "ext2_bmap: dind data alloc failed inum=%d lbn=%ld\n",
             ip->inum, (uint64)(lbn + EXT2_NDIR_BLOCKS + nindirect));
      }
    }
    ext2_brelse(ib);
    ext2_brelse(b);
    return blockno;
  }

  lbn -= ndindirect;
  if((uint64)lbn >= (uint64)ndindirect * nindirect)
    return 0;

  if(ip->din.i_block[EXT2_TIND_BLOCK] == 0){
    if(!alloc)
      return 0;
    if((blockno = ext2_balloc(ip->fs)) == 0)
    {
      KDBG(DBG_PROC, "ext2_bmap: tind table alloc failed inum=%d\n", ip->inum);
      return 0;
    }
    ip->din.i_block[EXT2_TIND_BLOCK] = blockno;
    ip->din.i_blocks += ext2_block_sectors(ip->fs);
    ip->dirty = 1;
  }

  b = ext2_bget(ip->fs, ip->din.i_block[EXT2_TIND_BLOCK]);
  if(b == 0)
    return 0;
  a = (uint *)b->data;
  first = lbn / ndindirect;
  rem = lbn % ndindirect;
  second = rem / nindirect;
  third = rem % nindirect;
  blockno = a[first];
  if(blockno == 0 && alloc){
    blockno = ext2_balloc(ip->fs);
    if(blockno != 0){
      a[first] = blockno;
      ip->din.i_blocks += ext2_block_sectors(ip->fs);
      ip->dirty = 1;
      ext2_mark_dirty(b);
    } else {
      KDBG(DBG_PROC, "ext2_bmap: tind second-level alloc failed inum=%d first=%d\n",
           ip->inum, first);
    }
  }
  if(blockno == 0){
    ext2_brelse(b);
    return 0;
  }

  ib = ext2_bget(ip->fs, blockno);
  if(ib == 0){
    ext2_brelse(b);
    return 0;
  }
  ia = (uint *)ib->data;
  blockno = ia[second];
  if(blockno == 0 && alloc){
    blockno = ext2_balloc(ip->fs);
    if(blockno != 0){
      ia[second] = blockno;
      ip->din.i_blocks += ext2_block_sectors(ip->fs);
      ip->dirty = 1;
      ext2_mark_dirty(ib);
    } else {
      KDBG(DBG_PROC, "ext2_bmap: tind third-level alloc failed inum=%d first=%d second=%d\n",
           ip->inum, first, second);
    }
  }
  if(blockno == 0){
    ext2_brelse(ib);
    ext2_brelse(b);
    return 0;
  }

  jb = ext2_bget(ip->fs, blockno);
  if(jb == 0){
    ext2_brelse(ib);
    ext2_brelse(b);
    return 0;
  }
  ja = (uint *)jb->data;
  blockno = ja[third];
  if(blockno == 0 && alloc){
    blockno = ext2_balloc(ip->fs);
    if(blockno != 0){
      ja[third] = blockno;
      ip->din.i_blocks += ext2_block_sectors(ip->fs);
      ip->dirty = 1;
      ext2_mark_dirty(jb);
    } else {
      KDBG(DBG_PROC, "ext2_bmap: tind data alloc failed inum=%d first=%d second=%d third=%d\n",
           ip->inum, first, second, third);
    }
  }
  ext2_brelse(jb);
  ext2_brelse(ib);
  ext2_brelse(b);
  return blockno;
}

static void
ext2_itrunc(struct ext2_inode_ref *ip)
{
  struct ext2_cache_entry *b;
  struct ext2_cache_entry *ib;
  struct ext2_cache_entry *jb;
  uint *a;
  uint *ia;
  uint *ja;
  uint nindirect;

  nindirect = ext2_nindirect(ip->fs);
  if(ext2_mark_fs_dirty(ip->fs) < 0)
    panic("ext2_itrunc dirty");

  if(EXT2_S_ISLNK(ip->din.i_mode) && ip->din.i_blocks == 0){
    memset(ip->din.i_block, 0, sizeof(ip->din.i_block));
    ip->din.i_size = 0;
    ip->din.i_blocks = 0;
    ip->dirty = 1;
    ip->last_read_valid = 0;
    return;
  }

  for(int i = 0; i < EXT2_NDIR_BLOCKS; i++){
    if(ip->din.i_block[i]){
      ext2_bfree(ip->fs, ip->din.i_block[i]);
      ip->din.i_block[i] = 0;
    }
  }

  if(ip->din.i_block[EXT2_IND_BLOCK]){
    b = ext2_bget(ip->fs, ip->din.i_block[EXT2_IND_BLOCK]);
    if(b == 0)
      panic("ext2_itrunc");
    a = (uint *)b->data;
    for(uint i = 0; i < nindirect; i++){
      if(a[i])
        ext2_bfree(ip->fs, a[i]);
    }
    ext2_brelse(b);
    ext2_bfree(ip->fs, ip->din.i_block[EXT2_IND_BLOCK]);
    ip->din.i_block[EXT2_IND_BLOCK] = 0;
  }

  if(ip->din.i_block[EXT2_DIND_BLOCK]){
    b = ext2_bget(ip->fs, ip->din.i_block[EXT2_DIND_BLOCK]);
    if(b == 0)
      panic("ext2_itrunc dind");
    a = (uint *)b->data;
    for(uint i = 0; i < nindirect; i++){
      if(a[i] == 0)
        continue;
      ib = ext2_bget(ip->fs, a[i]);
      if(ib == 0){
        ext2_brelse(b);
        panic("ext2_itrunc dind leaf");
      }
      ia = (uint *)ib->data;
      for(uint j = 0; j < nindirect; j++){
        if(ia[j])
          ext2_bfree(ip->fs, ia[j]);
      }
      ext2_brelse(ib);
      ext2_bfree(ip->fs, a[i]);
    }
    ext2_brelse(b);
    ext2_bfree(ip->fs, ip->din.i_block[EXT2_DIND_BLOCK]);
    ip->din.i_block[EXT2_DIND_BLOCK] = 0;
  }

  if(ip->din.i_block[EXT2_TIND_BLOCK]){
    b = ext2_bget(ip->fs, ip->din.i_block[EXT2_TIND_BLOCK]);
    if(b == 0)
      panic("ext2_itrunc tind");
    a = (uint *)b->data;
    for(uint i = 0; i < nindirect; i++){
      if(a[i] == 0)
        continue;
      ib = ext2_bget(ip->fs, a[i]);
      if(ib == 0){
        ext2_brelse(b);
        panic("ext2_itrunc tind second");
      }
      ia = (uint *)ib->data;
      for(uint j = 0; j < nindirect; j++){
        if(ia[j] == 0)
          continue;
        jb = ext2_bget(ip->fs, ia[j]);
        if(jb == 0){
          ext2_brelse(ib);
          ext2_brelse(b);
          panic("ext2_itrunc tind third");
        }
        ja = (uint *)jb->data;
        for(uint k = 0; k < nindirect; k++){
          if(ja[k])
            ext2_bfree(ip->fs, ja[k]);
        }
        ext2_brelse(jb);
        ext2_bfree(ip->fs, ia[j]);
      }
      ext2_brelse(ib);
      ext2_bfree(ip->fs, a[i]);
    }
    ext2_brelse(b);
    ext2_bfree(ip->fs, ip->din.i_block[EXT2_TIND_BLOCK]);
    ip->din.i_block[EXT2_TIND_BLOCK] = 0;
  }

  ip->din.i_size = 0;
  ip->din.i_blocks = 0;
  ip->dirty = 1;
  ip->last_read_valid = 0;
}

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
  struct ext2_cache_entry *e, *victim, *dirtyvictim;

restart:
  acquire(&ext2bcache.lock);
  victim = 0;
  dirtyvictim = 0;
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
    if(e->ref == 0 && e->dirty != 0 && e->image_ino == fs->image_ino &&
       (dirtyvictim == 0 || e->lastuse < dirtyvictim->lastuse))
      dirtyvictim = e;
  }

  if(victim == 0){
    if(dirtyvictim){
      dirtyvictim->ref++;
      release(&ext2bcache.lock);
      acquiresleep(&dirtyvictim->lock);
      begin_op();
      if(dirtyvictim->dirty &&
         ext2_image_io(fs, ext2_block_offset(fs, dirtyvictim->blockno),
                       (char *)dirtyvictim->data, fs->block_size, 1) == 0){
        acquire(&ext2bcache.lock);
        dirtyvictim->dirty = 0;
        dirtyvictim->prefetched = 0;
        dirtyvictim->lastuse = ++ext2bcache.clock;
        ext2bcache.writebacks++;
        dirtyvictim->ref--;
        release(&ext2bcache.lock);
      } else {
        acquire(&ext2bcache.lock);
        dirtyvictim->ref--;
        release(&ext2bcache.lock);
      }
      end_op();
      releasesleep(&dirtyvictim->lock);
      goto restart;
    }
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
    if(ext2_image_io(fs, ext2_block_offset(fs, blockno),
                     (char *)victim->data, fs->block_size, 0) < 0){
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
  if(ext2_image_io(fs, ext2_block_offset(fs, blockno),
                   (char *)victim->data, fs->block_size, 0) < 0){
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
  disk_offset = gd.bg_inode_table * fs->block_size + byte_offset;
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
  disk_offset = gd.bg_inode_table * fs->block_size + byte_offset;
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

static uchar
ext2_dtype_from_mode(ushort mode)
{
  if(EXT2_S_ISDIR(mode))
    return EXT2_FT_DIR;
  if(EXT2_S_ISREG(mode))
    return EXT2_FT_REG_FILE;
  if(EXT2_S_ISLNK(mode))
    return EXT2_FT_SYMLINK;
  return EXT2_FT_UNKNOWN;
}

static int
ext2_nameis(const char *name, uint len, const char *lit)
{
  uint litlen;

  litlen = strlen(lit);
  if(len != litlen)
    return 0;
  return strncmp(name, lit, len) == 0;
}

static int
ext2_visited_get(uchar *bits, uint inum)
{
  return (bits[inum >> 3] >> (inum & 7)) & 1;
}

static void
ext2_visited_set(uchar *bits, uint inum)
{
  bits[inum >> 3] |= 1 << (inum & 7);
}

static int
ext2_actual_links_fit(struct ext2_fs *fs)
{
  return fs->sb.s_inodes_count + 1 <= PGSIZE / sizeof(uint);
}

static int
ext2_mountpath(char *path, char *inner)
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
  uint block_size, dir_size, lbn, blockno, block_offset, name_len, next_off;

  if(!dir->valid || !EXT2_S_ISDIR(dir->din.i_mode))
    return -1;

  block_size = dir->fs->block_size;
  dir_size = dir->din.i_size;
  while(*off < dir_size){
    lbn = *off / block_size;
    blockno = ext2_bmap_readonly(dir, lbn);
    if(blockno == 0)
      return -1;
    if((b = ext2_bget(dir->fs, blockno)) == 0)
      return -1;

    block_offset = *off % block_size;
    if(block_offset + 8 > block_size){
      ext2_brelse(b);
      return -1;
    }
    raw = (struct ext2_dir_entry *)(b->data + block_offset);
    if(raw->rec_len < 8 || block_offset + raw->rec_len > block_size){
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

static ushort
ext2_dirent_reclen(uint namelen)
{
  return (8 + namelen + 3) & ~3;
}

static int
ext2_dirempty_locked(struct ext2_inode_ref *dp)
{
  struct ext2_dirent_info de;
  uint off = 0;

  while(1){
    int r = ext2_dir_next_locked(dp, &off, &de);
    if(r < 0)
      return 0;
    if(r == 0)
      return 1;
    if(!(de.name_len == 1 && de.name[0] == '.') &&
       !(de.name_len == 2 && de.name[0] == '.' && de.name[1] == '.'))
      return 0;
  }
}

static int
ext2_dirlink_locked(struct ext2_inode_ref *dp, char *name, uint inum, uchar file_type)
{
  struct ext2_inode_ref *ip;
  struct ext2_cache_entry *b;
  struct ext2_dir_entry *de, *newde;
  uint block_size, off, lbn, blockno, blockoff, nextoff, ideal, need;
  int namelen;

  if(!dp->valid || !EXT2_S_ISDIR(dp->din.i_mode))
    return -1;

  block_size = dp->fs->block_size;
  namelen = strlen(name);
  if(namelen < 1 || namelen > EXT2_NAME_LEN)
    return -1;
  need = ext2_dirent_reclen(namelen);

  if((ip = ext2_dir_lookup_locked(dp, name, 0)) != 0){
    ext2_iput(ip);
    return -1;
  }
  if(ext2_mark_fs_dirty(dp->fs) < 0)
    return -1;

  off = 0;
  while(off < dp->din.i_size){
    lbn = off / block_size;
    blockno = ext2_bmap(dp, lbn, 0);
    if(blockno == 0)
      return -1;
    b = ext2_bget(dp->fs, blockno);
    if(b == 0)
      return -1;

    blockoff = off % block_size;
    de = (struct ext2_dir_entry *)(b->data + blockoff);
    if(de->rec_len < 8 || blockoff + de->rec_len > block_size){
      ext2_brelse(b);
      return -1;
    }

    if(de->inode == 0 && de->rec_len >= need){
      memset((char *)de + 8, 0, de->rec_len - 8);
      de->inode = inum;
      de->name_len = namelen;
      de->file_type = file_type;
      memmove(de->name, name, namelen);
      ext2_mark_dirty(b);
      ext2_brelse(b);
      dp->last_read_valid = 0;
      return 0;
    }

    ideal = ext2_dirent_reclen(de->name_len);
    if(de->inode != 0 && de->rec_len >= ideal + need){
      newde = (struct ext2_dir_entry *)((char *)de + ideal);
      memset((char *)newde, 0, de->rec_len - ideal);
      newde->inode = inum;
      newde->rec_len = de->rec_len - ideal;
      newde->name_len = namelen;
      newde->file_type = file_type;
      memmove(newde->name, name, namelen);
      de->rec_len = ideal;
      ext2_mark_dirty(b);
      ext2_brelse(b);
      dp->last_read_valid = 0;
      return 0;
    }

    nextoff = off + de->rec_len;
    ext2_brelse(b);
    off = nextoff;
  }

  if(dp->din.i_size % block_size != 0)
    return -1;
  lbn = dp->din.i_size / block_size;
  blockno = ext2_bmap(dp, lbn, 1);
  if(blockno == 0)
    return -1;
  b = ext2_bget(dp->fs, blockno);
  if(b == 0)
    return -1;

  memset(b->data, 0, block_size);
  de = (struct ext2_dir_entry *)b->data;
  de->inode = inum;
  de->rec_len = block_size;
  de->name_len = namelen;
  de->file_type = file_type;
  memmove(de->name, name, namelen);
  ext2_mark_dirty(b);
  ext2_brelse(b);

  dp->din.i_size += block_size;
  dp->dirty = 1;
  dp->last_read_valid = 0;
  return 0;
}

static int
ext2_dirunlink_locked(struct ext2_inode_ref *dp, char *name)
{
  struct ext2_cache_entry *b;
  struct ext2_dir_entry *de, *prev;
  uint block_size, off, lbn, blockno, blockoff, prev_blockoff, nextoff;
  uint namelen;

  if(!dp->valid || !EXT2_S_ISDIR(dp->din.i_mode))
    return -1;

  block_size = dp->fs->block_size;
  namelen = strlen(name);
  if(ext2_mark_fs_dirty(dp->fs) < 0)
    return -1;
  off = 0;
  prev_blockoff = block_size;
  while(off < dp->din.i_size){
    lbn = off / block_size;
    blockno = ext2_bmap(dp, lbn, 0);
    if(blockno == 0)
      return -1;
    b = ext2_bget(dp->fs, blockno);
    if(b == 0)
      return -1;

    prev_blockoff = block_size;
    while(off < dp->din.i_size){
      blockoff = off % block_size;
      if(blockoff == 0)
        prev_blockoff = block_size;
      de = (struct ext2_dir_entry *)(b->data + blockoff);
      if(de->rec_len < 8 || blockoff + de->rec_len > block_size){
        ext2_brelse(b);
        return -1;
      }
      nextoff = off + de->rec_len;
      if(de->inode != 0 && de->name_len == namelen &&
         strncmp(name, de->name, namelen) == 0){
        if(prev_blockoff < block_size){
          prev = (struct ext2_dir_entry *)(b->data + prev_blockoff);
          prev->rec_len += de->rec_len;
        } else {
          de->inode = 0;
          de->file_type = EXT2_FT_UNKNOWN;
          memset(de->name, 0, de->rec_len - 8);
        }
        ext2_mark_dirty(b);
        ext2_brelse(b);
        dp->last_read_valid = 0;
        return 0;
      }
      prev_blockoff = blockoff;
      off = nextoff;
      if(off % block_size == 0)
        break;
    }
    ext2_brelse(b);
  }
  return -1;
}

static void
ext2_ifree_locked(struct ext2_inode_ref *ip)
{
  struct ext2_group_desc gd;
  struct ext2_cache_entry *b;
  struct ext2_dinode zero;
  uint group, bi;
  uchar mask;
  int isdir;

  isdir = EXT2_S_ISDIR(ip->din.i_mode);
  group = (ip->inum - 1) / ip->fs->sb.s_inodes_per_group;
  bi = (ip->inum - 1) % ip->fs->sb.s_inodes_per_group;
  if(ext2_read_group_desc(ip->fs, group, &gd) < 0)
    panic("ext2_ifree gd");
  if(ext2_mark_fs_dirty(ip->fs) < 0)
    panic("ext2_ifree dirty");

  b = ext2_bget(ip->fs, gd.bg_inode_bitmap);
  if(b == 0)
    panic("ext2_ifree bitmap");

  mask = 1 << (bi % 8);
  if((b->data[bi / 8] & mask) == 0){
    ext2_brelse(b);
    panic("ext2_ifree free");
  }
  b->data[bi / 8] &= ~mask;
  ext2_mark_dirty(b);
  ext2_brelse(b);

  gd.bg_free_inodes_count++;
  ip->fs->sb.s_free_inodes_count++;
  if(isdir && gd.bg_used_dirs_count > 0)
    gd.bg_used_dirs_count--;
  if(ext2_write_group_desc(ip->fs, group, &gd) < 0 || ext2_write_super(ip->fs) < 0)
    panic("ext2_ifree write");

  memset(&zero, 0, sizeof(zero));
  if(ext2_write_dinode(ip->fs, ip->inum, &zero) < 0)
    panic("ext2_ifree dinode");
  memset(&ip->din, 0, sizeof(ip->din));
  ip->dirty = 0;
  ip->valid = 1;
  ip->last_read_valid = 0;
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
    begin_op();
    if(ip->dirty && ext2_write_dinode(fs, ip->inum, &ip->din) == 0){
      ip->dirty = 0;
      flushed++;
    }
    end_op();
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
    begin_op();
    if(e->dirty && ext2_image_io(fs, ext2_block_offset(fs, e->blockno),
                                 (char *)e->data, fs->block_size, 1) == 0){
      e->dirty = 0;
      e->prefetched = 0;
      flushed++;
      acquire(&ext2bcache.lock);
      ext2bcache.writebacks++;
      release(&ext2bcache.lock);
    }
    end_op();
    releasesleep(&e->lock);

    acquire(&ext2bcache.lock);
    e->ref--;
    e->lastuse = ++ext2bcache.clock;
    release(&ext2bcache.lock);
  }

  return flushed;
}

static int
ext2_has_dirty(struct ext2_fs *fs)
{
  acquire(&ext2bcache.lock);
  for(int i = 0; i < NEXT2BUF; i++){
    if(ext2bcache.buf[i].image_ino == fs->image_ino && ext2bcache.buf[i].dirty){
      release(&ext2bcache.lock);
      return 1;
    }
  }
  release(&ext2bcache.lock);

  acquire(&ext2icache.lock);
  for(int i = 0; i < NEXT2INODE; i++){
    if(ext2icache.inode[i].image_ino == fs->image_ino && ext2icache.inode[i].dirty){
      release(&ext2icache.lock);
      return 1;
    }
  }
  release(&ext2icache.lock);
  return 0;
}

static int
ext2_mark_fs_clean(struct ext2_fs *fs)
{
  int ret = 0;

  if((fs->opened_unclean && fs->session_dirty == 0) ||
     fs->session_dirty == 0 || ext2_has_dirty(fs))
    return 0;
  if((fs->sb.s_state & EXT2_VALID_FS) != 0 ||
     (fs->sb.s_state & EXT2_ERROR_FS) != 0)
    return 0;

  fs->sb.s_state |= EXT2_VALID_FS;
  begin_op();
  if(ext2_write_super(fs) < 0)
    ret = -1;
  end_op();
  if(ret == 0)
    fs->session_dirty = 0;
  return ret == 0 ? 1 : -1;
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
  fs->block_size = ext2_block_size_from_log(sb.s_log_block_size);
  if(fs->block_size == 0){
    ext2_close_image(fs);
    return -1;
  }
  fs->inode_size = sb.s_inode_size ? sb.s_inode_size : 128;
  fs->group_desc_start = sb.s_first_data_block + 1;
  fs->groups_count = (sb.s_blocks_count - sb.s_first_data_block + sb.s_blocks_per_group - 1)
                   / sb.s_blocks_per_group;
  fs->opened_unclean = (sb.s_state & EXT2_VALID_FS) == 0 ||
                       (sb.s_state & EXT2_ERROR_FS) != 0;
  fs->session_dirty = 0;
  KDBG(DBG_PROC, "ext2_open_image: blocks=%d free_blocks=%d inodes=%d free_inodes=%d groups=%d state=%d\n",
       fs->sb.s_blocks_count, fs->sb.s_free_blocks_count,
       fs->sb.s_inodes_count, fs->sb.s_free_inodes_count, fs->groups_count,
       fs->sb.s_state);
  if(fs->opened_unclean){
    KDBG(DBG_PROC, "ext2_open_image: previous ext2 session was not cleanly synced\n");
  }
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
  uint block_size;

  if(ext2_image_io(fs, EXT2_SUPERBLOCK_OFFSET, (char *)sb, sizeof(*sb), 0) < 0)
    return -1;
  if(sb->s_magic != EXT2_SUPER_MAGIC)
    return -1;
  block_size = ext2_block_size_from_log(sb->s_log_block_size);
  if(block_size == 0)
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
  offset = fs->group_desc_start * fs->block_size + index * sizeof(*gd);
  return ext2_image_io(fs, offset, (char *)gd, sizeof(*gd), 0);
}

static int
ext2_scan_group_counts(struct ext2_fs *fs, uint group, struct ext2_group_desc *gd,
                       uint *free_blocks, uint *free_inodes, uint *actual_dirs)
{
  struct ext2_cache_entry *b;
  struct ext2_dinode dip;
  uint first_block, blocks_in_group, inodes_in_group;

  if(ext2_read_group_desc(fs, group, gd) < 0)
    return -1;

  first_block = fs->sb.s_first_data_block + group * fs->sb.s_blocks_per_group;
  blocks_in_group = fs->sb.s_blocks_per_group;
  if(first_block >= fs->sb.s_blocks_count)
    blocks_in_group = 0;
  else if(first_block + blocks_in_group > fs->sb.s_blocks_count)
    blocks_in_group = fs->sb.s_blocks_count - first_block;

  inodes_in_group = fs->sb.s_inodes_per_group;
  if(group * fs->sb.s_inodes_per_group >= fs->sb.s_inodes_count)
    inodes_in_group = 0;
  else if((group + 1) * fs->sb.s_inodes_per_group > fs->sb.s_inodes_count)
    inodes_in_group = fs->sb.s_inodes_count - group * fs->sb.s_inodes_per_group;

  b = ext2_bget(fs, gd->bg_block_bitmap);
  if(b == 0)
    return -1;
  *free_blocks = ext2_count_free_bits(b->data, blocks_in_group);
  ext2_brelse(b);

  b = ext2_bget(fs, gd->bg_inode_bitmap);
  if(b == 0)
    return -1;
  *free_inodes = ext2_count_free_bits(b->data, inodes_in_group);
  *actual_dirs = 0;
  for(uint inode_index = 0; inode_index < inodes_in_group; inode_index++){
    uint inum;

    if(!ext2_bitmap_bit_is_set(b->data, inode_index))
      continue;
    inum = group * fs->sb.s_inodes_per_group + inode_index + 1;
    if(ext2_read_dinode(fs, inum, &dip) < 0){
      ext2_brelse(b);
      return -1;
    }
    if(EXT2_S_ISDIR(dip.i_mode))
      (*actual_dirs)++;
  }
  ext2_brelse(b);
  return 0;
}

int
ext2_scan_metadata(struct ext2_fs *fs, struct ext2scaninfo *st)
{
  struct ext2_group_desc gd;
  uint group;

  memset(st, 0, sizeof(*st));
  st->sb_free_blocks_count = fs->sb.s_free_blocks_count;
  st->sb_free_inodes_count = fs->sb.s_free_inodes_count;
  st->first_bad_block_group = fs->groups_count;
  st->first_bad_inode_group = fs->groups_count;
  st->first_bad_dir_group = fs->groups_count;

  for(group = 0; group < fs->groups_count; group++){
    uint free_blocks, free_inodes, actual_dirs;

    if(ext2_scan_group_counts(fs, group, &gd, &free_blocks, &free_inodes,
                              &actual_dirs) < 0)
      return -1;

    st->gd_free_blocks_count += gd.bg_free_blocks_count;
    st->gd_free_inodes_count += gd.bg_free_inodes_count;
    st->gd_used_dirs_count += gd.bg_used_dirs_count;

    st->bitmap_free_blocks_count += free_blocks;
    st->bitmap_free_inodes_count += free_inodes;
    st->actual_used_dirs_count += actual_dirs;
    if(free_blocks != gd.bg_free_blocks_count){
      st->block_group_mismatches++;
      if(st->first_bad_block_group == fs->groups_count)
        st->first_bad_block_group = group;
    }
    if(free_inodes != gd.bg_free_inodes_count){
      st->inode_group_mismatches++;
      if(st->first_bad_inode_group == fs->groups_count)
        st->first_bad_inode_group = group;
    }
    if(actual_dirs != gd.bg_used_dirs_count){
      st->dir_group_mismatches++;
      if(st->first_bad_dir_group == fs->groups_count)
        st->first_bad_dir_group = group;
    }
  }

  st->sb_vs_gd_blocks_ok = st->sb_free_blocks_count == st->gd_free_blocks_count;
  st->sb_vs_gd_inodes_ok = st->sb_free_inodes_count == st->gd_free_inodes_count;
  st->gd_vs_bitmap_blocks_ok = st->gd_free_blocks_count == st->bitmap_free_blocks_count;
  st->gd_vs_bitmap_inodes_ok = st->gd_free_inodes_count == st->bitmap_free_inodes_count;
  st->gd_vs_actual_dirs_ok = st->gd_used_dirs_count == st->actual_used_dirs_count;
  return 0;
}

int
ext2_repair_metadata(struct ext2_fs *fs, struct ext2repairinfo *ri)
{
  struct ext2_group_desc gd;
  uint actual_free_blocks = 0;
  uint actual_free_inodes = 0;
  int marked_dirty = 0;

  memset(ri, 0, sizeof(*ri));
  if(ext2_scan_metadata(fs, &ri->before) < 0)
    return -1;
  if(ri->before.block_group_mismatches > 0 ||
     ri->before.inode_group_mismatches > 0 ||
     ri->before.dir_group_mismatches > 0 ||
     !ri->before.sb_vs_gd_blocks_ok ||
     !ri->before.sb_vs_gd_inodes_ok ||
     !ri->before.gd_vs_bitmap_blocks_ok ||
     !ri->before.gd_vs_bitmap_inodes_ok ||
     !ri->before.gd_vs_actual_dirs_ok){
    if(ext2_mark_fs_error(fs) < 0)
      return -1;
    ri->error_marked = 1;
    marked_dirty = 1;
  }

  for(uint group = 0; group < fs->groups_count; group++){
    uint free_blocks, free_inodes, actual_dirs;
    int group_changed = 0;

    if(ext2_scan_group_counts(fs, group, &gd, &free_blocks, &free_inodes,
                              &actual_dirs) < 0)
      return -1;
    actual_free_blocks += free_blocks;
    actual_free_inodes += free_inodes;

    if(gd.bg_free_blocks_count != free_blocks){
      gd.bg_free_blocks_count = free_blocks;
      ri->repaired_group_block_fields++;
      group_changed = 1;
    }
    if(gd.bg_free_inodes_count != free_inodes){
      gd.bg_free_inodes_count = free_inodes;
      ri->repaired_group_inode_fields++;
      group_changed = 1;
    }
    if(gd.bg_used_dirs_count != actual_dirs){
      gd.bg_used_dirs_count = actual_dirs;
      ri->repaired_group_dir_fields++;
      group_changed = 1;
    }
    if(!group_changed)
      continue;
    if(!marked_dirty){
      if(ext2_mark_fs_dirty(fs) < 0)
        return -1;
      marked_dirty = 1;
    }
    if(ext2_write_group_desc(fs, group, &gd) < 0)
      return -1;
    ri->repaired_groups++;
  }

  if(fs->sb.s_free_blocks_count != actual_free_blocks){
    if(!marked_dirty){
      if(ext2_mark_fs_dirty(fs) < 0)
        return -1;
      marked_dirty = 1;
    }
    fs->sb.s_free_blocks_count = actual_free_blocks;
    ri->repaired_superblock_fields++;
  }
  if(fs->sb.s_free_inodes_count != actual_free_inodes){
    if(!marked_dirty){
      if(ext2_mark_fs_dirty(fs) < 0)
        return -1;
      marked_dirty = 1;
    }
    fs->sb.s_free_inodes_count = actual_free_inodes;
    ri->repaired_superblock_fields++;
  }
  if(marked_dirty && ext2_write_super(fs) < 0)
    return -1;

  if(ext2_scan_metadata(fs, &ri->after) < 0)
    return -1;
  if(ri->after.block_group_mismatches == 0 &&
     ri->after.inode_group_mismatches == 0 &&
     ri->after.dir_group_mismatches == 0 &&
     ri->after.sb_vs_gd_blocks_ok &&
     ri->after.sb_vs_gd_inodes_ok &&
     ri->after.gd_vs_bitmap_blocks_ok &&
     ri->after.gd_vs_bitmap_inodes_ok &&
     ri->after.gd_vs_actual_dirs_ok &&
     (fs->sb.s_state & EXT2_ERROR_FS) != 0){
    if(ext2_clear_fs_error(fs) < 0)
      return -1;
    ri->error_cleared = 1;
  }
  return ri->repaired_superblock_fields + ri->repaired_group_block_fields
       + ri->repaired_group_inode_fields + ri->repaired_group_dir_fields;
}

static int
ext2_repair_tree_walk(struct ext2_inode_ref *dir, uint parentinum,
                      uchar *visited, uint visited_bits,
                      uint *actual_links, uint links_cap,
                      struct ext2treefixinfo *ti)
{
  struct ext2_cache_entry *b;
  struct ext2_dir_entry *de;
  struct ext2_inode_ref *child;
  uint off, nextoff, lbn, blockno, blockoff, dir_size;
  uint childinum, desired_inum, name_len;
  uchar expected_type;
  int descend, saw_dot, saw_dotdot;

  if(dir->inum >= visited_bits){
    ti->scan_errors++;
    return -1;
  }
  if(ext2_visited_get(visited, dir->inum)){
    ti->revisit_skips++;
    return 0;
  }
  ext2_visited_set(visited, dir->inum);

  if(ext2_ilock(dir) < 0){
    ti->scan_errors++;
    return -1;
  }
  if(!dir->valid || !EXT2_S_ISDIR(dir->din.i_mode)){
    ti->scan_errors++;
    ext2_iunlock(dir);
    return -1;
  }

  ti->dirs_scanned++;
  saw_dot = 0;
  saw_dotdot = 0;
  off = 0;
  while(off < dir->din.i_size){
    dir_size = dir->din.i_size;
    lbn = off / dir->fs->block_size;
    blockno = ext2_bmap(dir, lbn, 0);
    if(blockno == 0){
      ti->scan_errors++;
      ext2_iunlock(dir);
      return -1;
    }
    if((b = ext2_bget(dir->fs, blockno)) == 0){
      ti->scan_errors++;
      ext2_iunlock(dir);
      return -1;
    }

    blockoff = off % dir->fs->block_size;
    if(blockoff + 8 > dir->fs->block_size){
      ti->scan_errors++;
      ext2_brelse(b);
      ext2_iunlock(dir);
      return -1;
    }
    de = (struct ext2_dir_entry *)(b->data + blockoff);
    if(de->rec_len < 8 || blockoff + de->rec_len > dir->fs->block_size){
      ti->scan_errors++;
      ext2_brelse(b);
      ext2_iunlock(dir);
      return -1;
    }

    nextoff = off + de->rec_len;
    childinum = 0;
    desired_inum = 0;
    descend = 0;
    if(de->inode != 0){
      expected_type = EXT2_FT_UNKNOWN;
      name_len = de->name_len;
      if(name_len > de->rec_len - 8)
        name_len = de->rec_len - 8;
      ti->dirents_scanned++;

      if(ext2_nameis(de->name, name_len, ".")){
        desired_inum = dir->inum;
        expected_type = EXT2_FT_DIR;
        saw_dot = 1;
      } else if(ext2_nameis(de->name, name_len, "..")){
        desired_inum = parentinum;
        expected_type = EXT2_FT_DIR;
        saw_dotdot = 1;
      } else {
        child = ext2_iget(dir->fs, de->inode);
        if(child != 0){
          if(ext2_ilock(child) < 0){
            ti->scan_errors++;
            ext2_iput(child);
            ext2_brelse(b);
            ext2_iunlock(dir);
            return -1;
          }
          expected_type = ext2_dtype_from_mode(child->din.i_mode);
          desired_inum = child->inum;
          if(expected_type == EXT2_FT_DIR &&
             child->inum < visited_bits &&
             !ext2_visited_get(visited, child->inum)){
            childinum = child->inum;
            descend = 1;
          }
          ext2_iunlock(child);
          ext2_iput(child);
        }
      }

      if(desired_inum != 0 && desired_inum < links_cap)
        actual_links[desired_inum]++;

      if((ext2_nameis(de->name, name_len, ".") ||
          ext2_nameis(de->name, name_len, "..")) &&
         de->inode != desired_inum){
        if(ext2_mark_fs_dirty(dir->fs) < 0){
          ext2_brelse(b);
          ext2_iunlock(dir);
          return -1;
        }
        de->inode = desired_inum;
        ext2_mark_dirty(b);
        if(ext2_nameis(de->name, name_len, "."))
          ti->repaired_dot_inums++;
        else
          ti->repaired_dotdot_inums++;
      }

      if(expected_type == EXT2_FT_UNKNOWN){
        ti->skipped_unknown_targets++;
      } else if(de->file_type != expected_type){
        if(ext2_mark_fs_dirty(dir->fs) < 0){
          ext2_brelse(b);
          ext2_iunlock(dir);
          return -1;
        }
        de->file_type = expected_type;
        ext2_mark_dirty(b);
        ti->repaired_dirent_file_types++;
      }
    }

    ext2_brelse(b);
    off = nextoff;

    if(descend){
      ext2_iunlock(dir);
      child = ext2_iget(dir->fs, childinum);
      if(child == 0){
        ti->scan_errors++;
        return -1;
      }
      if(ext2_repair_tree_walk(child, dir->inum, visited, visited_bits,
                               actual_links, links_cap, ti) < 0){
        ext2_iput(child);
        return -1;
      }
      ext2_iput(child);
      if(ext2_ilock(dir) < 0){
        ti->scan_errors++;
        return -1;
      }
      if(!dir->valid || !EXT2_S_ISDIR(dir->din.i_mode)){
        ti->scan_errors++;
        ext2_iunlock(dir);
        return -1;
      }
      if(dir->din.i_size != dir_size){
        ti->scan_errors++;
        ext2_iunlock(dir);
        return -1;
      }
    }
  }

  if(!saw_dot){
    if(ext2_dirlink_locked(dir, ".", dir->inum, EXT2_FT_DIR) < 0){
      ti->scan_errors++;
      ext2_iunlock(dir);
      return -1;
    }
    ti->added_dot_entries++;
    if(dir->inum < links_cap)
      actual_links[dir->inum]++;
  }
  if(!saw_dotdot){
    if(ext2_dirlink_locked(dir, "..", parentinum, EXT2_FT_DIR) < 0){
      ti->scan_errors++;
      ext2_iunlock(dir);
      return -1;
    }
    ti->added_dotdot_entries++;
    if(parentinum < links_cap)
      actual_links[parentinum]++;
  }

  ext2_iunlock(dir);
  return 0;
}

int
ext2_repair_dirent_filetypes(struct ext2_fs *fs, struct ext2treefixinfo *ti)
{
  struct ext2_inode_ref *root;
  uchar *visited;
  uint *actual_links;
  uint visited_bits;
  uint links_cap;

  memset(ti, 0, sizeof(*ti));

  visited = kalloc();
  actual_links = kalloc();
  if(visited == 0 || actual_links == 0){
    kfree(visited);
    kfree(actual_links);
    return -1;
  }
  memset(visited, 0, PGSIZE);
  memset(actual_links, 0, PGSIZE);
  visited_bits = PGSIZE * 8;
  links_cap = PGSIZE / sizeof(uint);
  if(fs->sb.s_inodes_count + 1 > visited_bits || !ext2_actual_links_fit(fs)){
    kfree(visited);
    kfree(actual_links);
    return -1;
  }

  root = ext2_iget(fs, EXT2_ROOT_INO);
  if(root == 0){
    kfree(visited);
    kfree(actual_links);
    return -1;
  }
  if(ext2_repair_tree_walk(root, EXT2_ROOT_INO, visited, visited_bits,
                           actual_links, links_cap, ti) < 0){
    ext2_iput(root);
    kfree(visited);
    kfree(actual_links);
    return -1;
  }
  ext2_iput(root);

  for(uint inum = 1; inum <= fs->sb.s_inodes_count && inum < links_cap; inum++){
    if(actual_links[inum] == 0)
      continue;
    root = ext2_iget(fs, inum);
    if(root == 0){
      ti->scan_errors++;
      kfree(visited);
      kfree(actual_links);
      return -1;
    }
    if(ext2_ilock(root) < 0){
      ext2_iput(root);
      ti->scan_errors++;
      kfree(visited);
      kfree(actual_links);
      return -1;
    }
    if(root->din.i_links_count != actual_links[inum]){
      if(ext2_mark_fs_dirty(fs) < 0){
        ext2_iunlock(root);
        ext2_iput(root);
        kfree(visited);
        kfree(actual_links);
        return -1;
      }
      root->din.i_links_count = actual_links[inum];
      root->dirty = 1;
      ti->repaired_nlinks++;
    }
    ext2_iunlock(root);
    ext2_iput(root);
  }

  kfree(visited);
  kfree(actual_links);
  return ti->repaired_dirent_file_types +
         ti->repaired_dot_inums +
         ti->repaired_dotdot_inums +
         ti->added_dot_entries +
         ti->added_dotdot_entries +
         ti->repaired_nlinks;
}

static int
ext2_collect_reachable_walk(struct ext2_inode_ref *dir, uchar *visited,
                            uint visited_bits, struct ext2orphanfixinfo *oi)
{
  struct ext2_cache_entry *b;
  struct ext2_dir_entry *de;
  struct ext2_inode_ref *child;
  uint off, nextoff, lbn, blockno, blockoff, name_len;
  uint childinum;
  int descend;

  if(dir->inum >= visited_bits){
    oi->scan_errors++;
    return -1;
  }
  if(ext2_visited_get(visited, dir->inum))
    return 0;
  ext2_visited_set(visited, dir->inum);
  oi->reachable_inodes++;

  if(ext2_ilock(dir) < 0){
    oi->scan_errors++;
    return -1;
  }
  if(!dir->valid || !EXT2_S_ISDIR(dir->din.i_mode)){
    oi->scan_errors++;
    ext2_iunlock(dir);
    return -1;
  }

  oi->dirs_scanned++;
  off = 0;
  while(off < dir->din.i_size){
    lbn = off / dir->fs->block_size;
    blockno = ext2_bmap(dir, lbn, 0);
    if(blockno == 0){
      oi->scan_errors++;
      ext2_iunlock(dir);
      return -1;
    }
    if((b = ext2_bget(dir->fs, blockno)) == 0){
      oi->scan_errors++;
      ext2_iunlock(dir);
      return -1;
    }

    blockoff = off % dir->fs->block_size;
    if(blockoff + 8 > dir->fs->block_size){
      oi->scan_errors++;
      ext2_brelse(b);
      ext2_iunlock(dir);
      return -1;
    }
    de = (struct ext2_dir_entry *)(b->data + blockoff);
    if(de->rec_len < 8 || blockoff + de->rec_len > dir->fs->block_size){
      oi->scan_errors++;
      ext2_brelse(b);
      ext2_iunlock(dir);
      return -1;
    }

    nextoff = off + de->rec_len;
    childinum = 0;
    descend = 0;
    if(de->inode != 0){
      oi->dirents_scanned++;
      if(de->inode > dir->fs->sb.s_inodes_count){
        oi->scan_errors++;
      } else {
        name_len = de->name_len;
        if(name_len > de->rec_len - 8)
          name_len = de->rec_len - 8;
        if(ext2_nameis(de->name, name_len, ".") ||
           ext2_nameis(de->name, name_len, "..")){
          if(!ext2_visited_get(visited, de->inode)){
            ext2_visited_set(visited, de->inode);
            oi->reachable_inodes++;
          }
        } else {
          child = ext2_iget(dir->fs, de->inode);
          if(child == 0){
            oi->scan_errors++;
          } else {
            if(ext2_ilock(child) < 0){
              oi->scan_errors++;
              ext2_iput(child);
              ext2_brelse(b);
              ext2_iunlock(dir);
              return -1;
            }
            if(EXT2_S_ISDIR(child->din.i_mode)){
              if(child->inum < visited_bits &&
                 !ext2_visited_get(visited, child->inum)){
                childinum = child->inum;
                descend = 1;
              }
            } else if(child->inum < visited_bits &&
                      !ext2_visited_get(visited, child->inum)){
              ext2_visited_set(visited, child->inum);
              oi->reachable_inodes++;
            }
            ext2_iunlock(child);
            ext2_iput(child);
          }
        }
      }
    }
    ext2_brelse(b);
    off = nextoff;

    if(descend){
      ext2_iunlock(dir);
      child = ext2_iget(dir->fs, childinum);
      if(child == 0){
        oi->scan_errors++;
        return -1;
      }
      if(ext2_collect_reachable_walk(child, visited, visited_bits, oi) < 0){
        ext2_iput(child);
        return -1;
      }
      ext2_iput(child);
      if(ext2_ilock(dir) < 0){
        oi->scan_errors++;
        return -1;
      }
      if(!dir->valid || !EXT2_S_ISDIR(dir->din.i_mode)){
        oi->scan_errors++;
        ext2_iunlock(dir);
        return -1;
      }
    }
  }

  ext2_iunlock(dir);
  return 0;
}

static int
ext2_fix_orphan_dir_root_locked(struct ext2_inode_ref *dir, uint parentinum,
                                struct ext2orphanfixinfo *oi)
{
  struct ext2_cache_entry *b;
  struct ext2_dir_entry *de;
  uint off, nextoff, lbn, blockno, blockoff, name_len;
  int saw_dot, saw_dotdot;

  if(!dir->valid || !EXT2_S_ISDIR(dir->din.i_mode))
    return -1;

  saw_dot = 0;
  saw_dotdot = 0;
  off = 0;
  while(off < dir->din.i_size){
    lbn = off / dir->fs->block_size;
    blockno = ext2_bmap(dir, lbn, 0);
    if(blockno == 0)
      return -1;
    if((b = ext2_bget(dir->fs, blockno)) == 0)
      return -1;

    blockoff = off % dir->fs->block_size;
    if(blockoff + 8 > dir->fs->block_size){
      ext2_brelse(b);
      return -1;
    }
    de = (struct ext2_dir_entry *)(b->data + blockoff);
    if(de->rec_len < 8 || blockoff + de->rec_len > dir->fs->block_size){
      ext2_brelse(b);
      return -1;
    }
    nextoff = off + de->rec_len;
    if(de->inode != 0){
      name_len = de->name_len;
      if(name_len > de->rec_len - 8)
        name_len = de->rec_len - 8;
      if(ext2_nameis(de->name, name_len, ".")){
        saw_dot = 1;
        if(de->inode != dir->inum || de->file_type != EXT2_FT_DIR){
          if(ext2_mark_fs_dirty(dir->fs) < 0){
            ext2_brelse(b);
            return -1;
          }
          de->inode = dir->inum;
          de->file_type = EXT2_FT_DIR;
          ext2_mark_dirty(b);
          oi->repaired_root_dot++;
        }
      } else if(ext2_nameis(de->name, name_len, "..")){
        saw_dotdot = 1;
        if(de->inode != parentinum || de->file_type != EXT2_FT_DIR){
          if(ext2_mark_fs_dirty(dir->fs) < 0){
            ext2_brelse(b);
            return -1;
          }
          de->inode = parentinum;
          de->file_type = EXT2_FT_DIR;
          ext2_mark_dirty(b);
          oi->repaired_root_dotdot++;
        }
      }
    }
    ext2_brelse(b);
    off = nextoff;
  }

  if(!saw_dot){
    if(ext2_dirlink_locked(dir, ".", dir->inum, EXT2_FT_DIR) < 0)
      return -1;
    oi->added_root_dot++;
  }
  if(!saw_dotdot){
    if(ext2_dirlink_locked(dir, "..", parentinum, EXT2_FT_DIR) < 0)
      return -1;
    oi->added_root_dotdot++;
  }

  return 0;
}

static int
ext2_get_lostfound_locked(struct ext2_fs *fs, struct ext2_inode_ref **outdp,
                          struct ext2orphanfixinfo *oi)
{
  struct ext2_inode_ref *dp;

  if((dp = ext2_namei(fs, "/lost+found")) == 0){
    if(ext2_mkdir_path(fs, "/lost+found") < 0)
      return -1;
    oi->created_lostfound++;
    if((dp = ext2_namei(fs, "/lost+found")) == 0)
      return -1;
  }
  ext2_bind_inode_fs(dp, fs);
  if(ext2_ilock(dp) < 0){
    ext2_iput(dp);
    return -1;
  }
  if(!dp->valid || !EXT2_S_ISDIR(dp->din.i_mode)){
    ext2_iunlockput(dp);
    return -1;
  }
  *outdp = dp;
  return 0;
}

static int
ext2_pick_orphan_dir_name_locked(struct ext2_inode_ref *dp, uint inum,
                                 char *name, int namesz)
{
  struct ext2_inode_ref *ip;
  char digits[16];
  int ndigits, pos, tmp;

  for(int attempt = 0; attempt < 1000; attempt++){
    ndigits = 0;
    tmp = inum;
    do {
      digits[ndigits++] = '0' + (tmp % 10);
      tmp /= 10;
    } while(tmp > 0 && ndigits < (int)sizeof(digits));

    if(attempt == 0){
      if(namesz < 12 + ndigits)
        return -1;
      memmove(name, "orphan-dir-", 11);
      pos = 11;
      while(ndigits > 0)
        name[pos++] = digits[--ndigits];
      name[pos] = 0;
    } else {
      char adigits[16];
      int nadigits;

      nadigits = 0;
      tmp = attempt;
      do {
        adigits[nadigits++] = '0' + (tmp % 10);
        tmp /= 10;
      } while(tmp > 0 && nadigits < (int)sizeof(adigits));
      if(namesz < 13 + ndigits + nadigits)
        return -1;
      memmove(name, "orphan-dir-", 11);
      pos = 11;
      tmp = ndigits;
      while(tmp > 0)
        name[pos++] = digits[--tmp];
      name[pos++] = '-';
      while(nadigits > 0)
        name[pos++] = adigits[--nadigits];
      name[pos] = 0;
    }
    if((ip = ext2_dir_lookup_locked(dp, name, 0)) == 0)
      return 0;
    ext2_iput(ip);
  }
  return -1;
}

static void
ext2_drop_block_ref(uint *refs, uint blockno)
{
  if(refs && refs[blockno] > 0)
    refs[blockno]--;
}

static int
ext2_try_reclaim_orphan_block(struct ext2_fs *fs, uint blockno, uint *refs,
                              struct ext2orphanfixinfo *oi, int tree_block,
                              int *had_bad)
{
  uint cur_refs;
  int allocated;

  if(blockno == 0)
    return 0;
  if(blockno < fs->sb.s_first_data_block || blockno >= fs->sb.s_blocks_count){
    oi->skipped_invalid_block_refs++;
    if(had_bad)
      *had_bad = 1;
    return 0;
  }

  cur_refs = refs ? refs[blockno] : 0;
  allocated = ext2_block_is_marked_allocated(fs, blockno);
  if(cur_refs == 1 && allocated){
    ext2_bfree(fs, blockno);
    if(tree_block)
      oi->reclaimed_unique_tree_blocks++;
    else
      oi->reclaimed_unique_data_blocks++;
  } else if(cur_refs > 1){
    oi->skipped_duplicate_block_refs++;
    if(had_bad)
      *had_bad = 1;
  } else if(!allocated){
    oi->skipped_free_bitmap_block_refs++;
    if(had_bad)
      *had_bad = 1;
  }
  ext2_drop_block_ref(refs, blockno);
  return 0;
}

static int
ext2_salvage_orphan_tree_block(struct ext2_fs *fs, uint blockno, int depth,
                               uint *refs, struct ext2orphanfixinfo *oi,
                               int *had_bad)
{
  struct ext2_cache_entry *b;
  uint *a;
  uint nindirect;

  if(blockno == 0)
    return 0;
  if(blockno < fs->sb.s_first_data_block || blockno >= fs->sb.s_blocks_count){
    oi->skipped_invalid_block_refs++;
    if(had_bad)
      *had_bad = 1;
    return 0;
  }

  b = ext2_bget(fs, blockno);
  if(b == 0)
    return -1;
  a = (uint *)b->data;
  nindirect = ext2_nindirect(fs);
  for(uint i = 0; i < nindirect; i++){
    if(a[i] == 0)
      continue;
    if(depth == 1){
      if(ext2_try_reclaim_orphan_block(fs, a[i], refs, oi, 0, had_bad) < 0){
        ext2_brelse(b);
        return -1;
      }
    } else if(ext2_salvage_orphan_tree_block(fs, a[i], depth - 1, refs, oi,
                                             had_bad) < 0){
      ext2_brelse(b);
      return -1;
    }
  }
  ext2_brelse(b);
  return ext2_try_reclaim_orphan_block(fs, blockno, refs, oi, 1, had_bad);
}

static int
ext2_reclaim_orphan_nondir_locked(struct ext2_inode_ref *ip, uint *refs,
                                  struct ext2orphanfixinfo *oi)
{
  int isreg, had_bad;

  if(!ip->valid || EXT2_S_ISDIR(ip->din.i_mode))
    return -1;

  isreg = EXT2_S_ISREG(ip->din.i_mode);
  had_bad = 0;
  oi->reclaimed_bytes += ip->din.i_size;
  oi->reclaimed_sectors += ip->din.i_blocks;

  if(!(EXT2_S_ISLNK(ip->din.i_mode) && ip->din.i_blocks == 0)){
    for(int i = 0; i < EXT2_NDIR_BLOCKS; i++){
      if(ip->din.i_block[i] == 0)
        continue;
      if(ext2_try_reclaim_orphan_block(ip->fs, ip->din.i_block[i], refs, oi, 0,
                                       &had_bad) < 0)
        return -1;
      ip->din.i_block[i] = 0;
    }
    if(ip->din.i_block[EXT2_IND_BLOCK] != 0){
      if(ext2_salvage_orphan_tree_block(ip->fs, ip->din.i_block[EXT2_IND_BLOCK],
                                        1, refs, oi, &had_bad) < 0)
        return -1;
      ip->din.i_block[EXT2_IND_BLOCK] = 0;
    }
    if(ip->din.i_block[EXT2_DIND_BLOCK] != 0){
      if(ext2_salvage_orphan_tree_block(ip->fs, ip->din.i_block[EXT2_DIND_BLOCK],
                                        2, refs, oi, &had_bad) < 0)
        return -1;
      ip->din.i_block[EXT2_DIND_BLOCK] = 0;
    }
    if(ip->din.i_block[EXT2_TIND_BLOCK] != 0){
      if(ext2_salvage_orphan_tree_block(ip->fs, ip->din.i_block[EXT2_TIND_BLOCK],
                                        3, refs, oi, &had_bad) < 0)
        return -1;
      ip->din.i_block[EXT2_TIND_BLOCK] = 0;
    }
  }

  ip->din.i_size = 0;
  ip->din.i_blocks = 0;
  if(had_bad){
    if(isreg)
      oi->salvaged_bad_files++;
    else
      oi->salvaged_bad_other++;
  }
  ext2_ifree_locked(ip);
  if(isreg)
    oi->reclaimed_files++;
  else
    oi->reclaimed_other++;
  return 0;
}

int
ext2_reclaim_orphan_files(struct ext2_fs *fs, struct ext2orphanfixinfo *oi)
{
  struct ext2blockscaninfo blockscan;
  struct ext2_inode_ref *root, *ip, *lostfound;
  uchar *visited;
  uint *refs;
  uint *owners;
  uint visited_bits;
  uint start;
  uint inums[64];
  char name[EXT2_NAME_LEN + 1];

  memset(oi, 0, sizeof(*oi));
  visited = kalloc();
  refs = kalloc();
  owners = kalloc();
  if(visited == 0)
    return -1;
  if(refs == 0 || owners == 0){
    kfree(visited);
    if(refs)
      kfree((char *)refs);
    if(owners)
      kfree((char *)owners);
    return -1;
  }
  memset(visited, 0, PGSIZE);
  memset(refs, 0, PGSIZE);
  memset(owners, 0, PGSIZE);
  visited_bits = PGSIZE * 8;
  if(fs->sb.s_inodes_count + 1 > visited_bits ||
     fs->sb.s_blocks_count * sizeof(uint) > PGSIZE){
    kfree(visited);
    kfree((char *)refs);
    kfree((char *)owners);
    return -1;
  }
  memset(&blockscan, 0, sizeof(blockscan));
  blockscan.first_duplicate_block = 0xFFFFFFFF;
  blockscan.first_invalid_block = 0xFFFFFFFF;
  blockscan.first_free_bitmap_block = 0xFFFFFFFF;
  if(ext2_collect_block_refs(fs, &blockscan, refs, owners) < 0){
    kfree(visited);
    kfree((char *)refs);
    kfree((char *)owners);
    return -1;
  }

  root = ext2_iget(fs, EXT2_ROOT_INO);
  if(root == 0){
    kfree(visited);
    kfree((char *)refs);
    kfree((char *)owners);
    return -1;
  }
  if(ext2_collect_reachable_walk(root, visited, visited_bits, oi) < 0){
    ext2_iput(root);
    kfree(visited);
    kfree((char *)refs);
    kfree((char *)owners);
    return -1;
  }
  ext2_iput(root);

  start = 1;
  while(1){
    int n = ext2_allocated_inodes_from(fs, inums, NELEM(inums), &start);
    if(n < 0){
      oi->scan_errors++;
      kfree(visited);
      kfree((char *)refs);
      kfree((char *)owners);
      return -1;
    }
    if(n == 0)
      break;
    for(int i = 0; i < n; i++){
      uint inum = inums[i];
      int isreg;

      if(inum < fs->sb.s_first_ino || inum >= visited_bits)
        continue;
      if(ext2_visited_get(visited, inum))
        continue;

      ip = ext2_iget(fs, inum);
      if(ip == 0){
        oi->scan_errors++;
        kfree(visited);
        kfree((char *)refs);
        kfree((char *)owners);
        return -1;
      }
      if(ext2_ilock(ip) < 0){
        ext2_iput(ip);
        oi->scan_errors++;
        kfree(visited);
        kfree((char *)refs);
        kfree((char *)owners);
        return -1;
      }

      if(EXT2_S_ISDIR(ip->din.i_mode)){
        oi->unreachable_dirs_found++;
        if(ext2_get_lostfound_locked(fs, &lostfound, oi) < 0){
          ext2_iunlock(ip);
          ext2_iput(ip);
          oi->scan_errors++;
          kfree(visited);
          kfree((char *)refs);
          kfree((char *)owners);
          return -1;
        }
        if(ext2_pick_orphan_dir_name_locked(lostfound, ip->inum, name,
                                            sizeof(name)) < 0){
          ext2_iunlockput(lostfound);
          ext2_iunlock(ip);
          ext2_iput(ip);
          oi->scan_errors++;
          kfree(visited);
          kfree((char *)refs);
          kfree((char *)owners);
          return -1;
        }
        if(ext2_dirlink_locked(lostfound, name, ip->inum, EXT2_FT_DIR) < 0){
          ext2_iunlockput(lostfound);
          ext2_iunlock(ip);
          ext2_iput(ip);
          oi->scan_errors++;
          kfree(visited);
          kfree((char *)refs);
          kfree((char *)owners);
          return -1;
        }
        lostfound->din.i_links_count++;
        lostfound->dirty = 1;
        if(ext2_fix_orphan_dir_root_locked(ip, lostfound->inum, oi) < 0){
          ext2_iunlockput(lostfound);
          ext2_iunlock(ip);
          ext2_iput(ip);
          oi->scan_errors++;
          kfree(visited);
          kfree((char *)refs);
          kfree((char *)owners);
          return -1;
        }
        ext2_iunlockput(lostfound);
        ext2_iunlock(ip);
        if(ext2_collect_reachable_walk(ip, visited, visited_bits, oi) < 0){
          ext2_iput(ip);
          kfree(visited);
          kfree((char *)refs);
          kfree((char *)owners);
          return -1;
        }
        oi->reattached_dirs++;
        ext2_iput(ip);
        continue;
      }
      isreg = EXT2_S_ISREG(ip->din.i_mode);
      if(isreg)
        oi->unreachable_files_found++;
      else
        oi->unreachable_other_found++;
      if(ext2_reclaim_orphan_nondir_locked(ip, refs, oi) < 0){
        ext2_iunlock(ip);
        ext2_iput(ip);
        oi->scan_errors++;
        kfree(visited);
        kfree((char *)refs);
        kfree((char *)owners);
        return -1;
      }
      ext2_iunlock(ip);
      ext2_iput(ip);
    }
  }

  kfree(visited);
  kfree((char *)refs);
  kfree((char *)owners);
  return oi->reclaimed_files + oi->reclaimed_other + oi->reattached_dirs;
}

int
ext2_set_error_state(struct ext2_fs *fs, int clear)
{
  if(clear)
    return ext2_clear_fs_error(fs);
  return ext2_mark_fs_error(fs);
}

int
ext2_scan_block_refs(struct ext2_fs *fs, struct ext2blockscaninfo *st)
{
  uint *refs;
  uint *owners;

  memset(st, 0, sizeof(*st));
  st->first_duplicate_block = 0xFFFFFFFF;
  st->first_invalid_block = 0xFFFFFFFF;
  st->first_free_bitmap_block = 0xFFFFFFFF;
  refs = kalloc();
  owners = kalloc();
  if(refs == 0 || owners == 0){
    if(refs)
      kfree((char *)refs);
    if(owners)
      kfree((char *)owners);
    return -1;
  }
  if(fs->sb.s_blocks_count * sizeof(uint) > PGSIZE){
    kfree((char *)refs);
    kfree((char *)owners);
    return -1;
  }
  memset(refs, 0, PGSIZE);
  memset(owners, 0, PGSIZE);
  if(ext2_collect_block_refs(fs, st, refs, owners) < 0){
    kfree((char *)refs);
    kfree((char *)owners);
    return -1;
  }

  kfree((char *)refs);
  kfree((char *)owners);
  return 0;
}

int
ext2_repair_block_bitmap(struct ext2_fs *fs, struct ext2blockfixinfo *fi)
{
  struct ext2blockscaninfo st;
  struct ext2repairinfo ri;
  uint *refs;
  uint *owners;

  memset(fi, 0, sizeof(*fi));
  fi->first_repaired_block = 0xFFFFFFFF;

  refs = kalloc();
  owners = kalloc();
  if(refs == 0 || owners == 0){
    if(refs)
      kfree((char *)refs);
    if(owners)
      kfree((char *)owners);
    return -1;
  }
  if(fs->sb.s_blocks_count * sizeof(uint) > PGSIZE){
    kfree((char *)refs);
    kfree((char *)owners);
    return -1;
  }
  memset(refs, 0, PGSIZE);
  memset(owners, 0, PGSIZE);
  memset(&st, 0, sizeof(st));
  st.first_duplicate_block = 0xFFFFFFFF;
  st.first_invalid_block = 0xFFFFFFFF;
  st.first_free_bitmap_block = 0xFFFFFFFF;

  if(ext2_collect_block_refs(fs, &st, refs, owners) < 0){
    kfree((char *)refs);
    kfree((char *)owners);
    return -1;
  }

  fi->referenced_data_blocks = st.referenced_data_blocks;
  fi->referenced_tree_blocks = st.referenced_tree_blocks;
  fi->free_bitmap_refs_before = st.free_bitmap_refs;
  fi->duplicate_block_refs = st.duplicate_block_refs;
  fi->invalid_block_refs = st.invalid_block_refs;
  fi->zero_mode_unexpected = st.zero_mode_unexpected;
  fi->repairable = st.duplicate_block_refs == 0 &&
                   st.invalid_block_refs == 0 &&
                   st.zero_mode_unexpected == 0;

  if(fi->repairable){
    for(uint blockno = fs->sb.s_first_data_block; blockno < fs->sb.s_blocks_count; blockno++){
      if(refs[blockno] == 0)
        continue;
      if(ext2_block_is_marked_allocated(fs, blockno))
        continue;
      if(ext2_block_mark_allocated(fs, blockno) < 0){
        kfree((char *)refs);
        kfree((char *)owners);
        return -1;
      }
      if(fi->first_repaired_block == 0xFFFFFFFF)
        fi->first_repaired_block = blockno;
      fi->repaired_block_bits++;
    }
    if(fi->repaired_block_bits > 0){
      if(ext2_repair_metadata(fs, &ri) < 0){
        kfree((char *)refs);
        kfree((char *)owners);
        return -1;
      }
      fi->resynced_superblock_fields = ri.repaired_superblock_fields;
      fi->resynced_group_block_fields = ri.repaired_group_block_fields;
      fi->resynced_groups = ri.repaired_groups;
    }
  }

  kfree((char *)refs);
  kfree((char *)owners);
  return fi->repaired_block_bits;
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
  return ext2_bmap(ip, lbn, 0);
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
ext2_create_path(struct ext2_fs *fs, char *path, ushort mode, struct ext2_inode_ref **outip)
{
  struct ext2_inode_ref *dp, *ip, *existing;
  struct ext2_cache_entry *b;
  struct ext2_dir_entry *dot, *dotdot;
  char name[EXT2_NAME_LEN + 1];

  if(outip)
    *outip = 0;
  if(ext2_writes_blocked(fs))
    return -1;
  if((dp = ext2_nameiparent(fs, path, name)) == 0)
    return -1;
  if(name[0] == 0 ||
     (name[0] == '.' && name[1] == 0) ||
     (name[0] == '.' && name[1] == '.' && name[2] == 0)){
    ext2_iput(dp);
    return -1;
  }

  if(ext2_ilock(dp) < 0){
    ext2_iput(dp);
    return -1;
  }
  if((existing = ext2_dir_lookup_locked(dp, name, 0)) != 0){
    ext2_iunlockput(dp);
    if(EXT2_S_ISREG(mode) && ext2_ilock(existing) == 0){
      if(EXT2_S_ISREG(existing->din.i_mode)){
        ext2_iunlock(existing);
        if(outip)
          *outip = existing;
        else
          ext2_iput(existing);
        return 0;
      }
      ext2_iunlock(existing);
    }
    ext2_iput(existing);
    return -1;
  }

  if((ip = ext2_ialloc(fs, mode)) == 0){
    ext2_iunlockput(dp);
    return -1;
  }
  ext2_bind_inode_fs(ip, fs);
  if(ext2_ilock(ip) < 0){
    ext2_iput(ip);
    ext2_iunlockput(dp);
    return -1;
  }

  if(EXT2_S_ISDIR(mode)){
    if(ext2_bmap(ip, 0, 1) == 0)
      goto fail;
    b = ext2_bget(fs, ip->din.i_block[0]);
    if(b == 0)
      goto fail;
    memset(b->data, 0, fs->block_size);
    dot = (struct ext2_dir_entry *)b->data;
    dot->inode = ip->inum;
    dot->rec_len = ext2_dirent_reclen(1);
    dot->name_len = 1;
    dot->file_type = EXT2_FT_DIR;
    dot->name[0] = '.';

    dotdot = (struct ext2_dir_entry *)(b->data + dot->rec_len);
    dotdot->inode = dp->inum;
    dotdot->rec_len = fs->block_size - dot->rec_len;
    dotdot->name_len = 2;
    dotdot->file_type = EXT2_FT_DIR;
    dotdot->name[0] = '.';
    dotdot->name[1] = '.';
    ext2_mark_dirty(b);
    ext2_brelse(b);

    ip->din.i_size = fs->block_size;
    ip->din.i_links_count = 2;
  } else {
    ip->din.i_links_count = 1;
  }
  ip->dirty = 1;
  ip->last_read_valid = 0;

  if(ext2_dirlink_locked(dp, name, ip->inum,
                         EXT2_S_ISDIR(mode) ? EXT2_FT_DIR : EXT2_FT_REG_FILE) < 0)
    goto fail;
  if(EXT2_S_ISDIR(mode)){
    dp->din.i_links_count++;
    dp->dirty = 1;
  }

  ext2_iunlock(ip);
  ext2_iunlockput(dp);
  if(outip)
    *outip = ip;
  else
    ext2_iput(ip);
  return 0;

fail:
  ext2_itrunc(ip);
  ext2_ifree_locked(ip);
  ext2_iunlock(ip);
  ext2_iput(ip);
  ext2_iunlockput(dp);
  return -1;
}

int
ext2_mkdir_path(struct ext2_fs *fs, char *path)
{
  struct ext2_inode_ref *ip;

  if(ext2_create_path(fs, path, EXT2_DEFAULT_DIR_MODE, &ip) < 0)
    return -1;
  ext2_iput(ip);
  return 0;
}

int
ext2_link_path(struct ext2_fs *fs, char *old, char *new)
{
  struct ext2_inode_ref *dp, *ip;
  char name[EXT2_NAME_LEN + 1];

  if(ext2_writes_blocked(fs))
    return -1;
  if((ip = ext2_namei(fs, old)) == 0)
    return -1;
  ext2_bind_inode_fs(ip, fs);
  if(ext2_ilock(ip) < 0){
    ext2_iput(ip);
    return -1;
  }
  if(EXT2_S_ISDIR(ip->din.i_mode)){
    ext2_iunlock(ip);
    ext2_iput(ip);
    return -1;
  }

  if((dp = ext2_nameiparent(fs, new, name)) == 0){
    ext2_iunlock(ip);
    ext2_iput(ip);
    return -1;
  }
  if(name[0] == 0 ||
     (name[0] == '.' && name[1] == 0) ||
     (name[0] == '.' && name[1] == '.' && name[2] == 0)){
    ext2_iunlock(ip);
    ext2_iput(ip);
    ext2_iput(dp);
    return -1;
  }

  if(ext2_ilock(dp) < 0){
    ext2_iunlock(ip);
    ext2_iput(ip);
    ext2_iput(dp);
    return -1;
  }
  if(ext2_dirlink_locked(dp, name, ip->inum, ext2_dtype_from_mode(ip->din.i_mode)) < 0){
    ext2_iunlockput(dp);
    ext2_iunlock(ip);
    ext2_iput(ip);
    return -1;
  }

  ip->din.i_links_count++;
  ip->dirty = 1;
  ext2_iunlockput(dp);
  ext2_iunlock(ip);
  ext2_iput(ip);
  return 0;
}

int
ext2_unlink_path(struct ext2_fs *fs, char *path)
{
  struct ext2_inode_ref *dp, *ip;
  char name[EXT2_NAME_LEN + 1];

  if(ext2_writes_blocked(fs))
    return -1;
  if((dp = ext2_nameiparent(fs, path, name)) == 0)
    return -1;
  if(name[0] == 0 ||
     (name[0] == '.' && name[1] == 0) ||
     (name[0] == '.' && name[1] == '.' && name[2] == 0)){
    ext2_iput(dp);
    return -1;
  }

  if(ext2_ilock(dp) < 0){
    ext2_iput(dp);
    return -1;
  }
  if((ip = ext2_dir_lookup_locked(dp, name, 0)) == 0){
    ext2_iunlockput(dp);
    return -1;
  }
  ext2_bind_inode_fs(ip, fs);
  if(ext2_ilock(ip) < 0){
    ext2_iput(ip);
    ext2_iunlockput(dp);
    return -1;
  }
  if(EXT2_S_ISDIR(ip->din.i_mode) && !ext2_dirempty_locked(ip)){
    ext2_iunlock(ip);
    ext2_iput(ip);
    ext2_iunlockput(dp);
    return -1;
  }
  if(ext2_dirunlink_locked(dp, name) < 0){
    ext2_iunlock(ip);
    ext2_iput(ip);
    ext2_iunlockput(dp);
    return -1;
  }

  if(EXT2_S_ISDIR(ip->din.i_mode)){
    if(dp->din.i_links_count > 0){
      dp->din.i_links_count--;
      dp->dirty = 1;
    }
    ext2_itrunc(ip);
    ext2_ifree_locked(ip);
  } else {
    if(ip->din.i_links_count > 0)
      ip->din.i_links_count--;
    if(ip->din.i_links_count == 0){
      ext2_itrunc(ip);
      ext2_ifree_locked(ip);
    } else
      ip->dirty = 1;
  }

  ext2_iunlock(ip);
  ext2_iput(ip);
  ext2_iunlockput(dp);
  return 0;
}

int
ext2_detach_path(struct ext2_fs *fs, char *path, struct ext2detachinfo *di)
{
  struct ext2_inode_ref *dp, *ip;
  char name[EXT2_NAME_LEN + 1];

  memset(di, 0, sizeof(*di));
  if(ext2_writes_blocked(fs))
    return -1;
  if((dp = ext2_nameiparent(fs, path, name)) == 0)
    return -1;
  if(name[0] == 0 ||
     (name[0] == '.' && name[1] == 0) ||
     (name[0] == '.' && name[1] == '.' && name[2] == 0)){
    ext2_iput(dp);
    return -1;
  }

  if(ext2_ilock(dp) < 0){
    ext2_iput(dp);
    return -1;
  }
  if((ip = ext2_dir_lookup_locked(dp, name, 0)) == 0){
    ext2_iunlockput(dp);
    return -1;
  }
  ext2_bind_inode_fs(ip, fs);
  if(ext2_ilock(ip) < 0){
    ext2_iput(ip);
    ext2_iunlockput(dp);
    return -1;
  }
  if(EXT2_S_ISDIR(ip->din.i_mode)){
    ext2_iunlock(ip);
    ext2_iput(ip);
    ext2_iunlockput(dp);
    return -1;
  }
  if(ext2_dirunlink_locked(dp, name) < 0){
    ext2_iunlock(ip);
    ext2_iput(ip);
    ext2_iunlockput(dp);
    return -1;
  }

  di->inum = ip->inum;
  di->old_nlink = ip->din.i_links_count;
  di->file_type = ext2_dtype_from_mode(ip->din.i_mode);
  if(ip->din.i_links_count > 0)
    ip->din.i_links_count--;
  di->new_nlink = ip->din.i_links_count;
  di->became_orphan = ip->din.i_links_count == 0;
  ip->dirty = 1;
  di->detached = 1;

  ext2_iunlock(ip);
  ext2_iput(ip);
  ext2_iunlockput(dp);
  return 0;
}

int
ext2_readi(struct ext2_inode_ref *ip, int user_dst, uint64 dst, uint off, uint n)
{
  struct ext2_cache_entry *b;
  uint block_size, tot, m, lbn, nextbn, blockno, blockoff;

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
  block_size = ip->fs->block_size;

  for(tot = 0; tot < n; tot += m, off += m, dst += m){
    lbn = off / block_size;
    blockno = ext2_bmap_readonly(ip, lbn);
    if(blockno == 0)
      break;
    if((b = ext2_bget(ip->fs, blockno)) == 0)
      goto bad;

    blockoff = off % block_size;
    m = n - tot;
    if(m > block_size - blockoff)
      m = block_size - blockoff;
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
  uint block_size, tot, m, lbn, blockno, blockoff, endoff, startoff;

  if(ext2_ilock(ip) < 0)
    return -1;
  if(ext2_writes_blocked(ip->fs))
    goto bad;
  if(!EXT2_S_ISREG(ip->din.i_mode))
    goto bad;
  if(off + n < off)
    goto bad;
  block_size = ip->fs->block_size;
  if((uint64)off + n > (uint64)ext2_maxfile_blocks(ip->fs) * block_size)
    goto bad;
  if(n > 0 && ext2_mark_fs_dirty(ip->fs) < 0)
    goto bad;
  startoff = off;

  for(tot = 0; tot < n; tot += m, off += m, src += m){
    lbn = off / block_size;
    blockno = ext2_bmap(ip, lbn, 1);
    if(blockno == 0)
      break;
    if((b = ext2_bget(ip->fs, blockno)) == 0)
      goto bad;

    blockoff = off % block_size;
    m = n - tot;
    if(m > block_size - blockoff)
      m = block_size - blockoff;
    if(either_copyin((char *)b->data + blockoff, user_src, src, m) < 0){
      ext2_brelse(b);
      goto bad;
    }
    ext2_mark_dirty(b);
    ext2_brelse(b);
  }

  endoff = startoff + tot;
  if(tot != n){
    KDBG(DBG_PROC, "ext2_writei short: inum=%d startoff=%d req=%d wrote=%d endoff=%d\n",
         ip->inum, startoff, n, tot, endoff);
  }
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
  int cleaned;

  flushed = ext2_sync_blocks(fs);
  flushed += ext2_sync_inodes(fs);
  // sync_ext2 may open a fresh ext2_fs after writes made through another
  // descriptor/syscall.  Dirty cache entries prove this kernel session has
  // pending updates for the image, so allow this sync to mark it clean.
  if(flushed > 0)
    fs->session_dirty = 1;
  cleaned = ext2_mark_fs_clean(fs);
  if(cleaned > 0)
    flushed += cleaned;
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

int
ext2_is_path(char *path)
{
  char inner[MAXPATH];

  return ext2_mountpath(path, inner) == 0;
}

int
ext2_fopen(char *path, int omode, struct file *f)
{
  struct ext2_file *ef;
  char inner[MAXPATH];

  if(ext2_mountpath(path, inner) < 0)
    return -1;

  if((ef = (struct ext2_file *)kalloc()) == 0)
    return -1;
  memset(ef, 0, PGSIZE);

  begin_op();
  if(ext2_open_image(EXT2_IMAGE_PATH, &ef->fs) < 0)
    goto bad;
  if(((omode & O_CREATE) || (omode & O_TRUNC) ||
      (omode & O_WRONLY) || (omode & O_RDWR)) &&
     ext2_writes_blocked(&ef->fs))
    goto bad;
  if(omode & O_CREATE){
    if(ext2_create_path(&ef->fs, inner, EXT2_DEFAULT_FILE_MODE, &ef->ip) < 0)
      goto bad;
  } else if((ef->ip = ext2_namei(&ef->fs, inner)) == 0)
    goto bad;
  if(ext2_ilock(ef->ip) < 0)
    goto bad;
  if(EXT2_S_ISDIR(ef->ip->din.i_mode) && omode != O_RDONLY){
    ext2_iunlock(ef->ip);
    goto bad;
  }
  if((omode & O_TRUNC) && EXT2_S_ISREG(ef->ip->din.i_mode)){
    ext2_itrunc(ef->ip);
  }
  ext2_iunlock(ef->ip);
  end_op();

  f->type = FD_EXT2;
  f->off = 0;
  f->readable = !(omode & O_WRONLY);
  f->writable = (omode & O_WRONLY) || (omode & O_RDWR);
  f->ext2 = ef;
  return 0;

bad:
  if(ef->ip)
    ext2_iput(ef->ip);
  ext2_close_image(&ef->fs);
  end_op();
  kfree((void *)ef);
  return -1;
}

void
ext2_fclose(struct file *f)
{
  struct ext2_file *ef;

  ef = f->ext2;
  if(ef == 0)
    return;

  ext2_sync(&ef->fs);
  if(ef->ip)
    ext2_iput(ef->ip);
  ext2_close_image(&ef->fs);

  kfree((void *)ef);
  f->ext2 = 0;
}

int
ext2_fstat(struct file *f, uint64 addr)
{
  struct proc *p;
  struct stat st;
  struct ext2_file *ef;

  ef = f->ext2;
  if(ef == 0 || ef->ip == 0)
    return -1;

  ext2_bind_inode_fs(ef->ip, &ef->fs);
  memset(&st, 0, sizeof(st));
  if(ext2_ilock(ef->ip) < 0)
    return -1;
  st.dev = ROOTDEV;
  st.ino = ef->ip->inum;
  st.nlink = ef->ip->din.i_links_count;
  st.size = ef->ip->din.i_size;
  if(EXT2_S_ISDIR(ef->ip->din.i_mode))
    st.type = T_DIR;
  else if(EXT2_S_ISREG(ef->ip->din.i_mode))
    st.type = T_FILE;
  else
    st.type = T_DEVICE;
  ext2_iunlock(ef->ip);

  p = myproc();
  if(copyout(p->pagetable, addr, (char *)&st, sizeof(st)) < 0)
    return -1;
  return 0;
}

int
ext2_fread(struct file *f, uint64 addr, int n)
{
  struct ext2_file *ef;
  struct dirent de;
  struct ext2_dirent_info info;
  int copied, cc;

  ef = f->ext2;
  if(ef == 0 || ef->ip == 0 || f->readable == 0)
    return -1;

  ext2_bind_inode_fs(ef->ip, &ef->fs);
  if(ext2_ilock(ef->ip) < 0)
    return -1;
  if(EXT2_S_ISDIR(ef->ip->din.i_mode)){
    ext2_iunlock(ef->ip);
    if(n < sizeof(struct dirent))
      return -1;
    copied = 0;
    while(copied + sizeof(struct dirent) <= n){
      cc = ext2_dir_next(ef->ip, &f->off, &info);
      if(cc <= 0)
        break;
      memset(&de, 0, sizeof(de));
      de.inum = info.inum;
      memmove(de.name, info.name, strlen(info.name) < DIRSIZ ? strlen(info.name) : DIRSIZ);
      if(copyout(myproc()->pagetable, addr + copied, (char *)&de, sizeof(de)) < 0)
        return copied > 0 ? copied : -1;
      copied += sizeof(de);
    }
    return copied;
  }
  ext2_iunlock(ef->ip);

  cc = ext2_readi(ef->ip, 1, addr, f->off, n);
  if(cc > 0)
    f->off += cc;
  return cc;
}

int
ext2_fwrite(struct file *f, uint64 addr, int n)
{
  struct ext2_file *ef;
  int cc, i, n1;
  int max = EXT2_MAX_BLOCK_SIZE;

  ef = f->ext2;
  if(ef == 0 || ef->ip == 0 || f->writable == 0)
    return -1;

  ext2_bind_inode_fs(ef->ip, &ef->fs);
  if(ext2_writes_blocked(&ef->fs))
    return -1;
  i = 0;
  while(i < n){
    n1 = n - i;
    if(n1 > max)
      n1 = max;

    begin_op();
    cc = ext2_writei(ef->ip, 1, addr + i, f->off, n1);
    end_op();
    if(cc > 0)
      f->off += cc;
    if(cc != n1)
      break;
    i += cc;
  }

  return (i == n ? n : -1);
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
  else if(EXT2_S_ISLNK(ip->din.i_mode))
    st->file_type = EXT2_FT_SYMLINK;
  ext2_iunlock(ip);
}

int
ext2_readdir(struct ext2_inode_ref *dp, struct ext2dirent *ents, int maxent)
{
  uint off = 0;

  return ext2_readdir_from(dp, ents, maxent, &off);
}

int
ext2_readdir_from(struct ext2_inode_ref *dp, struct ext2dirent *ents, int maxent, uint *off)
{
  struct ext2_dirent_info de;
  int n = 0;

  if(maxent <= 0 || off == 0)
    return -1;
  if(ext2_ilock(dp) < 0)
    return -1;
  if(!EXT2_S_ISDIR(dp->din.i_mode)){
    ext2_iunlock(dp);
    return -1;
  }

  while(n < maxent){
    int r = ext2_dir_next_locked(dp, off, &de);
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

int
ext2_allocated_inodes_from(struct ext2_fs *fs, uint *inums, int maxent, uint *start)
{
  struct ext2_group_desc gd;
  struct ext2_cache_entry *b;
  uint cur, group, idx, inum, inodes_in_group;
  int n = 0;

  if(maxent <= 0 || start == 0)
    return -1;
  cur = *start;
  if(cur < 1)
    cur = 1;

  while(cur <= fs->sb.s_inodes_count && n < maxent){
    group = (cur - 1) / fs->sb.s_inodes_per_group;
    idx = (cur - 1) % fs->sb.s_inodes_per_group;
    if(ext2_read_group_desc(fs, group, &gd) < 0)
      return -1;
    b = ext2_bget(fs, gd.bg_inode_bitmap);
    if(b == 0)
      return -1;

    inodes_in_group = fs->sb.s_inodes_per_group;
    if(group * fs->sb.s_inodes_per_group >= fs->sb.s_inodes_count)
      inodes_in_group = 0;
    else if((group + 1) * fs->sb.s_inodes_per_group > fs->sb.s_inodes_count)
      inodes_in_group = fs->sb.s_inodes_count - group * fs->sb.s_inodes_per_group;

    while(idx < inodes_in_group && n < maxent){
      inum = group * fs->sb.s_inodes_per_group + idx + 1;
      cur = inum + 1;
      if(ext2_bitmap_bit_is_set(b->data, idx))
        inums[n++] = inum;
      idx++;
    }
    ext2_brelse(b);
  }

  *start = cur;
  return n;
}
