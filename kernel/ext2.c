#include "types.h"
#include "param.h"
#include "spinlock.h"
#include "sleeplock.h"
#include "riscv.h"
#include "defs.h"
#include "fs.h"
#include "buf.h"
#include "ext2.h"

struct ext2_mount {
  int valid;
  uint dev;
  uint block_size;
  uint inode_size;
  uint group_desc_start;
  uint groups_count;
  struct ext2_super_block sb;
};

static struct ext2_mount ext2mnt;

// 读取并缓存 ext2 超级块。
// 当前原型只接受 1KiB block 的 ext2 镜像，这样可以直接复用 xv6 的 BSIZE=1024 缓冲块。
static int
ext2_mount_readonly(uint dev, struct ext2_mount **mntout)
{
  struct buf *b;
  struct ext2_super_block sb;
  uint blocks;

  if(ext2mnt.valid && ext2mnt.dev == dev){
    *mntout = &ext2mnt;
    return 0;
  }

  b = bread_ext(dev, EXT2_SUPERBLOCK_BLOCKNO);
  memmove(&sb, b->data, sizeof(sb));
  brelse(b);

  if(sb.s_magic != EXT2_SUPER_MAGIC)
    return -1;

  if(sb.s_log_block_size != 0)
    return -1;

  if(sb.s_inode_size == 0)
    sb.s_inode_size = 128;
  if(sb.s_inode_size < sizeof(struct ext2_inode))
    return -1;
  if(sb.s_blocks_per_group == 0 || sb.s_inodes_per_group == 0)
    return -1;

  blocks = sb.s_blocks_count - sb.s_first_data_block;
  ext2mnt.valid = 1;
  ext2mnt.dev = dev;
  ext2mnt.block_size = BSIZE;
  ext2mnt.inode_size = sb.s_inode_size;
  ext2mnt.group_desc_start = 2;
  ext2mnt.groups_count = (blocks + sb.s_blocks_per_group - 1) / sb.s_blocks_per_group;
  ext2mnt.sb = sb;

  *mntout = &ext2mnt;
  return 0;
}

int
ext2_read_super(uint dev, struct ext2_super_block *sb)
{
  struct ext2_mount *mnt;

  if(ext2_mount_readonly(dev, &mnt) < 0)
    return -1;
  memmove(sb, &mnt->sb, sizeof(*sb));
  return 0;
}

int
ext2_read_group_desc(uint dev, uint index, struct ext2_group_desc *gd)
{
  struct ext2_mount *mnt;
  struct buf *b;
  uint byte_offset;
  uint blockno;
  uint offset;

  if(ext2_mount_readonly(dev, &mnt) < 0)
    return -1;
  if(index >= mnt->groups_count)
    return -1;

  byte_offset = index * sizeof(struct ext2_group_desc);
  blockno = mnt->group_desc_start + byte_offset / BSIZE;
  offset = byte_offset % BSIZE;
  if(offset + sizeof(struct ext2_group_desc) > BSIZE)
    return -1;

  b = bread_ext(dev, blockno);
  memmove(gd, b->data + offset, sizeof(*gd));
  brelse(b);
  return 0;
}

int
ext2_iget(uint dev, uint inum, struct ext2_inode *ip)
{
  struct ext2_mount *mnt;
  struct ext2_group_desc gd;
  struct buf *b;
  uint group_index;
  uint inode_index;
  uint byte_offset;
  uint blockno;
  uint offset;

  if(ext2_mount_readonly(dev, &mnt) < 0)
    return -1;
  if(inum == 0 || inum > mnt->sb.s_inodes_count)
    return -1;

  group_index = (inum - 1) / mnt->sb.s_inodes_per_group;
  inode_index = (inum - 1) % mnt->sb.s_inodes_per_group;
  if(ext2_read_group_desc(dev, group_index, &gd) < 0)
    return -1;

  byte_offset = inode_index * mnt->inode_size;
  blockno = gd.bg_inode_table + byte_offset / BSIZE;
  offset = byte_offset % BSIZE;
  if(offset + sizeof(struct ext2_inode) > BSIZE)
    return -1;

  b = bread_ext(dev, blockno);
  memmove(ip, b->data + offset, sizeof(*ip));
  brelse(b);
  return 0;
}

uint
ext2_bmap_readonly(uint dev, struct ext2_inode *ip, uint lbn)
{
  struct buf *b;
  uint *a;
  uint disk_block;

  if(lbn < EXT2_NDIR_BLOCKS)
    return ip->i_block[lbn];

  lbn -= EXT2_NDIR_BLOCKS;
  if(lbn >= NINDIRECT || ip->i_block[EXT2_IND_BLOCK] == 0)
    return 0;

  b = bread_ext(dev, ip->i_block[EXT2_IND_BLOCK]);
  a = (uint *)b->data;
  disk_block = a[lbn];
  brelse(b);
  return disk_block;
}

int
ext2_dir_next(uint dev, struct ext2_inode *dir, uint *off, struct ext2_dirent_info *info)
{
  struct buf *b;
  struct ext2_dir_entry *raw;
  uint dir_size;
  uint lbn;
  uint blockno;
  uint block_offset;
  uint name_len;
  uint next_off;

  if(!EXT2_S_ISDIR(dir->i_mode))
    return -1;

  dir_size = dir->i_size;
  while(*off < dir_size){
    lbn = *off / BSIZE;
    blockno = ext2_bmap_readonly(dev, dir, lbn);
    if(blockno == 0)
      return -1;

    b = bread_ext(dev, blockno);
    block_offset = *off % BSIZE;
    if(block_offset + 8 > BSIZE){
      brelse(b);
      return -1;
    }

    raw = (struct ext2_dir_entry *)(b->data + block_offset);
    if(raw->rec_len < 8 || block_offset + raw->rec_len > BSIZE){
      brelse(b);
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
      // ext2 目录项名不以 '\0' 结尾，这里转成便于后续 lookup/path 解析复用的内存格式。
      memmove(info->name, raw->name, name_len);
      info->name[name_len] = 0;
      brelse(b);
      *off = next_off;
      return 1;
    }

    brelse(b);
    *off = next_off;
  }

  return 0;
}

int
ext2_lookup(uint dev, struct ext2_inode *dir, const char *name,
            struct ext2_inode *out, uint *out_inum)
{
  struct ext2_dirent_info de;
  uint off;
  int namelen;

  off = 0;
  namelen = strlen(name);
  while(1){
    int r = ext2_dir_next(dev, dir, &off, &de);
    if(r <= 0)
      return -1;
    if(namelen == de.name_len && strncmp(name, de.name, EXT2_NAME_LEN) == 0){
      if(out_inum)
        *out_inum = de.inum;
      if(out && ext2_iget(dev, de.inum, out) < 0)
        return -1;
      return 0;
    }
  }
}
