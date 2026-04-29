// ext2 readonly path for the graduation-project stages.
// 本阶段使用“xv6 文件里的 ext2 镜像文件”作为后端，避免改动现有根文件系统启动链路。

#ifndef XV6_KERNEL_EXT2_H
#define XV6_KERNEL_EXT2_H

#include "types.h"

#define EXT2_SUPER_MAGIC           0xEF53
#define EXT2_SUPERBLOCK_OFFSET     1024
#define EXT2_MIN_BLOCK_SIZE        1024
#define EXT2_MAX_BLOCK_SIZE        4096
#define EXT2_ROOT_INO              2
#define EXT2_MOUNT_PREFIX          "/ext2"
#define EXT2_IMAGE_PATH            "/ext2.img"

#define EXT2_NDIR_BLOCKS           12
#define EXT2_IND_BLOCK             EXT2_NDIR_BLOCKS
#define EXT2_DIND_BLOCK            (EXT2_IND_BLOCK + 1)
#define EXT2_TIND_BLOCK            (EXT2_DIND_BLOCK + 1)
#define EXT2_N_BLOCKS              (EXT2_TIND_BLOCK + 1)

#define EXT2_NAME_LEN              255

#define EXT2_S_IFMT                0xF000
#define EXT2_S_IFREG               0x8000
#define EXT2_S_IFDIR               0x4000
#define EXT2_S_IFLNK               0xA000
#define EXT2_DEFAULT_FILE_MODE     (EXT2_S_IFREG | 0644)
#define EXT2_DEFAULT_DIR_MODE      (EXT2_S_IFDIR | 0755)

#define EXT2_FT_UNKNOWN            0
#define EXT2_FT_REG_FILE           1
#define EXT2_FT_DIR                2
#define EXT2_FT_SYMLINK            7

#define EXT2_VALID_FS              1
#define EXT2_ERROR_FS              2

#define EXT2_S_ISDIR(mode)         (((mode) & EXT2_S_IFMT) == EXT2_S_IFDIR)
#define EXT2_S_ISREG(mode)         (((mode) & EXT2_S_IFMT) == EXT2_S_IFREG)
#define EXT2_S_ISLNK(mode)         (((mode) & EXT2_S_IFMT) == EXT2_S_IFLNK)

struct ext2_super_block {
  uint   s_inodes_count;
  uint   s_blocks_count;
  uint   s_r_blocks_count;
  uint   s_free_blocks_count;
  uint   s_free_inodes_count;
  uint   s_first_data_block;
  uint   s_log_block_size;
  int    s_log_frag_size;
  uint   s_blocks_per_group;
  uint   s_frags_per_group;
  uint   s_inodes_per_group;
  uint   s_mtime;
  uint   s_wtime;
  ushort s_mnt_count;
  short  s_max_mnt_count;
  ushort s_magic;
  ushort s_state;
  ushort s_errors;
  ushort s_minor_rev_level;
  uint   s_lastcheck;
  uint   s_checkinterval;
  uint   s_creator_os;
  uint   s_rev_level;
  ushort s_def_resuid;
  ushort s_def_resgid;
  uint   s_first_ino;
  ushort s_inode_size;
  ushort s_block_group_nr;
  uint   s_feature_compat;
  uint   s_feature_incompat;
  uint   s_feature_ro_compat;
  uchar  s_uuid[16];
  char   s_volume_name[16];
  char   s_last_mounted[64];
  uint   s_algo_bitmap;
} __attribute__((packed));

struct ext2_group_desc {
  uint   bg_block_bitmap;
  uint   bg_inode_bitmap;
  uint   bg_inode_table;
  ushort bg_free_blocks_count;
  ushort bg_free_inodes_count;
  ushort bg_used_dirs_count;
  ushort bg_pad;
  uint   bg_reserved[3];
} __attribute__((packed));

struct ext2_dinode {
  ushort i_mode;
  ushort i_uid;
  uint   i_size;
  uint   i_atime;
  uint   i_ctime;
  uint   i_mtime;
  uint   i_dtime;
  ushort i_gid;
  ushort i_links_count;
  uint   i_blocks;
  uint   i_flags;
  uint   i_osd1;
  uint   i_block[EXT2_N_BLOCKS];
  uint   i_generation;
  uint   i_file_acl;
  uint   i_dir_acl;
  uint   i_faddr;
  uchar  i_osd2[12];
} __attribute__((packed));

struct ext2_dir_entry {
  uint   inode;
  ushort rec_len;
  uchar  name_len;
  uchar  file_type;
  char   name[];
} __attribute__((packed));

struct ext2_dirent_info {
  uint   inum;
  ushort rec_len;
  uchar  name_len;
  uchar  file_type;
  char   name[EXT2_NAME_LEN + 1];
};

struct ext2_fs {
  struct inode *image;
  uint image_ino;
  uint block_size;
  uint inode_size;
  uint group_desc_start;
  uint groups_count;
  int opened_unclean;
  int session_dirty;
  struct ext2_super_block sb;
};

struct ext2_inode_ref {
  uint inum;
  uint image_ino;
  int ref;
  int valid;
  int dirty;
  uint last_read_lbn;
  int last_read_valid;
  struct sleeplock lock;
  struct ext2_fs *fs;
  struct ext2_dinode din;
};

struct ext2_file {
  struct ext2_fs fs;
  struct ext2_inode_ref *ip;
};

#endif
