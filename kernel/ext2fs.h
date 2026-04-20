// Shared ext2 user/kernel interface for stage-10 readonly verification.

#ifndef XV6_KERNEL_EXT2FS_H
#define XV6_KERNEL_EXT2FS_H

#include "types.h"

#define EXT2_NAME_MAX 255

struct ext2stat {
  uint   inum;
  ushort mode;
  ushort nlink;
  uint   size;
  uchar  file_type;
};

struct ext2dirent {
  uint  inum;
  uchar file_type;
  char  name[EXT2_NAME_MAX + 1];
};

struct ext2cacheinfo {
  uint hits;
  uint misses;
  uint prefetches;
  uint prefetch_hits;
  uint delayed_writes;
  uint writebacks;
  uint syncs;
  uint dirty_blocks;
  uint dirty_inodes;
};

#endif
