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

struct ext2sbinfo {
  uint   block_size;
  uint   blocks_count;
  uint   free_blocks_count;
  uint   inodes_count;
  uint   free_inodes_count;
  uint   groups_count;
  uint   first_ino;
  uint   feature_compat;
  uint   feature_incompat;
  uint   feature_ro_compat;
  ushort state;
  uchar  clean;
  uchar  had_errors;
};

struct ext2scaninfo {
  uint sb_free_blocks_count;
  uint sb_free_inodes_count;
  uint gd_free_blocks_count;
  uint gd_free_inodes_count;
  uint gd_used_dirs_count;
  uint actual_used_dirs_count;
  uint bitmap_free_blocks_count;
  uint bitmap_free_inodes_count;
  uint block_group_mismatches;
  uint inode_group_mismatches;
  uint dir_group_mismatches;
  uint first_bad_block_group;
  uint first_bad_inode_group;
  uint first_bad_dir_group;
  uchar sb_vs_gd_blocks_ok;
  uchar sb_vs_gd_inodes_ok;
  uchar gd_vs_bitmap_blocks_ok;
  uchar gd_vs_bitmap_inodes_ok;
  uchar gd_vs_actual_dirs_ok;
};

struct ext2blockscaninfo {
  uint allocated_inodes;
  uint referenced_data_blocks;
  uint referenced_tree_blocks;
  uint duplicate_block_refs;
  uint invalid_block_refs;
  uint free_bitmap_refs;
  uint first_duplicate_block;
  uint first_duplicate_prev_inum;
  uint first_duplicate_inum;
  uint first_invalid_block;
  uint first_invalid_inum;
  uint first_free_bitmap_block;
  uint first_free_bitmap_inum;
  uint zero_mode_inodes;
  uint zero_mode_reserved;
  uint first_zero_mode_reserved_inum;
  uint zero_mode_unexpected;
  uint first_zero_mode_unexpected_inum;
};

struct ext2repairinfo {
  struct ext2scaninfo before;
  struct ext2scaninfo after;
  uint repaired_superblock_fields;
  uint repaired_group_block_fields;
  uint repaired_group_inode_fields;
  uint repaired_group_dir_fields;
  uint repaired_groups;
  uint sync_flushed;
  uchar error_marked;
  uchar error_cleared;
  ushort state_after;
  uchar clean_after;
  uchar had_errors_after;
};

struct ext2treefixinfo {
  uint dirs_scanned;
  uint dirents_scanned;
  uint repaired_dirent_file_types;
  uint repaired_dot_inums;
  uint repaired_dotdot_inums;
  uint added_dot_entries;
  uint added_dotdot_entries;
  uint repaired_nlinks;
  uint skipped_unknown_targets;
  uint revisit_skips;
  uint scan_errors;
  uint sync_flushed;
  ushort state_after;
  uchar clean_after;
  uchar had_errors_after;
};

struct ext2orphanfixinfo {
  uint dirs_scanned;
  uint dirents_scanned;
  uint reachable_inodes;
  uint unreachable_files_found;
  uint unreachable_dirs_found;
  uint unreachable_other_found;
  uint salvaged_bad_files;
  uint salvaged_bad_other;
  uint reclaimed_files;
  uint reclaimed_other;
  uint reclaimed_bytes;
  uint reclaimed_sectors;
  uint reclaimed_unique_data_blocks;
  uint reclaimed_unique_tree_blocks;
  uint skipped_duplicate_block_refs;
  uint skipped_invalid_block_refs;
  uint skipped_free_bitmap_block_refs;
  uint reattached_dirs;
  uint created_lostfound;
  uint repaired_root_dot;
  uint repaired_root_dotdot;
  uint added_root_dot;
  uint added_root_dotdot;
  uint skipped_dirs;
  uint skipped_other;
  uint scan_errors;
  uint sync_flushed;
  ushort state_after;
  uchar clean_after;
  uchar had_errors_after;
};

struct ext2blockfixinfo {
  uint referenced_data_blocks;
  uint referenced_tree_blocks;
  uint free_bitmap_refs_before;
  uint duplicate_block_refs;
  uint invalid_block_refs;
  uint zero_mode_unexpected;
  uint repaired_block_bits;
  uint first_repaired_block;
  uint resynced_superblock_fields;
  uint resynced_group_block_fields;
  uint resynced_groups;
  uint sync_flushed;
  uchar repairable;
  ushort state_after;
  uchar clean_after;
  uchar had_errors_after;
};

struct ext2detachinfo {
  uint inum;
  ushort old_nlink;
  ushort new_nlink;
  uchar file_type;
  uchar detached;
  uchar became_orphan;
  uint sync_flushed;
  ushort state_after;
  uchar clean_after;
  uchar had_errors_after;
};

#endif
