#include "kernel/types.h"
#include "kernel/ext2fs.h"
#include "user/user.h"

#define CHECK_MAX_ENTS 12
#define CHECK_MAX_INUMS 64
#define CHECK_PATH_MAX 256
#define CHECK_ZERO_MODE_RESERVED_SAMPLES 8
#define CHECK_RESERVED_LIVE_SAMPLES 8
#define CHECK_RESERVED_STATE_MAX 16

#define EXT2_FEATURE_COMPAT_HAS_JOURNAL 0x0004
#define EXT2_FEATURE_COMPAT_EXT_ATTR    0x0008
#define EXT2_FEATURE_COMPAT_RESIZE_INO  0x0010
#define EXT2_FEATURE_COMPAT_DIR_INDEX   0x0020
#define EXT2_FEATURE_COMPAT_EXCLUDE_INO 0x0080
#define EXT2_FEATURE_COMPAT_EXCLUDE_BMAP 0x0100

#define EXT2_FEATURE_INCOMPAT_FILETYPE  0x0002

#define EXT2_FEATURE_RO_COMPAT_SPARSE_SUPER 0x0001
#define EXT2_FEATURE_RO_COMPAT_LARGE_FILE   0x0002
#define EXT2_FEATURE_RO_COMPAT_BTREE_DIR    0x0004
#define EXT2_FEATURE_RO_COMPAT_HAS_SNAPSHOT 0x0080
#define EXT2_FEATURE_RO_COMPAT_REPLICA      0x0800

static int total_dirs;
static int total_files;
static int total_errors;
static int total_link_mismatches;
static int total_unreachable_inodes;
static int total_unreachable_files;
static int total_unreachable_dirs;
static int total_unreachable_other;
static int dirent_typed_entries;
static int dirent_unknown_entries;
static int dirent_filetype_mismatches;
static uint max_regular_file_size;
static char *visited_dirs;
static char *seen_inodes;
static char *allocated_inodes;
static uchar *reserved_states;
static uchar *reserved_file_types;
static uint visited_cap;
static uint *actual_links;
static ushort *declared_links;
static uchar *inode_is_dir;
static uint zero_mode_reserved_samples[CHECK_ZERO_MODE_RESERVED_SAMPLES];
static int zero_mode_reserved_sample_count;
static uint reserved_live_samples[CHECK_RESERVED_LIVE_SAMPLES];
static uchar reserved_live_file_types[CHECK_RESERVED_LIVE_SAMPLES];
static int reserved_live_sample_count;

static int
isdir(struct ext2stat *st)
{
  return (st->mode & 0xF000) == 0x4000;
}

static char *
reserved_inode_name(uint inum)
{
  switch(inum){
  case 1:
    return "bad_blocks";
  case 2:
    return "root";
  case 3:
    return "acl_idx";
  case 4:
    return "acl_data";
  case 5:
    return "boot_loader";
  case 6:
    return "undelete_dir";
  case 7:
    return "resize_inode";
  case 8:
    return "journal";
  case 9:
    return "exclude";
  case 10:
    return "replica";
  default:
    return "reserved";
  }
}

static char *
reserved_inode_state_name(uchar state)
{
  switch(state){
  case 1:
    return "free";
  case 2:
    return "zero";
  case 3:
    return "live";
  default:
    return "unknown";
  }
}

static char *
file_type_name(uchar file_type)
{
  switch(file_type){
  case 1:
    return "file";
  case 2:
    return "dir";
  case 7:
    return "symlink";
  default:
    return "other";
  }
}

static char *
feature_flag_name(int on)
{
  return on ? "on" : "off";
}

static char *
check_status_name(int ok)
{
  return ok ? "ok" : "mismatch";
}

static char *
feature_check_label(int code)
{
  switch(code){
  case 0:
    return "ok";
  case 1:
    return "mismatch";
  case 2:
    return "advisory";
  case 3:
    return "single_group";
  default:
    return "unknown";
  }
}

static void
print_compat_feature_names(uint bits)
{
  printf("ext2check: feature_names compat");
  if(bits == 0){
    printf(" none\n");
    return;
  }
  if(bits & EXT2_FEATURE_COMPAT_HAS_JOURNAL)
    printf(" has_journal");
  if(bits & EXT2_FEATURE_COMPAT_EXT_ATTR)
    printf(" ext_attr");
  if(bits & EXT2_FEATURE_COMPAT_RESIZE_INO)
    printf(" resize_inode");
  if(bits & EXT2_FEATURE_COMPAT_DIR_INDEX)
    printf(" dir_index");
  if(bits & EXT2_FEATURE_COMPAT_EXCLUDE_INO)
    printf(" exclude_inode");
  if(bits & EXT2_FEATURE_COMPAT_EXCLUDE_BMAP)
    printf(" exclude_bitmap");
  printf("\n");
}

static void
print_incompat_feature_names(uint bits)
{
  printf("ext2check: feature_names incompat");
  if(bits == 0){
    printf(" none\n");
    return;
  }
  if(bits & EXT2_FEATURE_INCOMPAT_FILETYPE)
    printf(" filetype");
  printf("\n");
}

static void
print_ro_compat_feature_names(uint bits)
{
  printf("ext2check: feature_names ro_compat");
  if(bits == 0){
    printf(" none\n");
    return;
  }
  if(bits & EXT2_FEATURE_RO_COMPAT_SPARSE_SUPER)
    printf(" sparse_super");
  if(bits & EXT2_FEATURE_RO_COMPAT_LARGE_FILE)
    printf(" large_file");
  if(bits & EXT2_FEATURE_RO_COMPAT_BTREE_DIR)
    printf(" btree_dir");
  if(bits & EXT2_FEATURE_RO_COMPAT_HAS_SNAPSHOT)
    printf(" has_snapshot");
  if(bits & EXT2_FEATURE_RO_COMPAT_REPLICA)
    printf(" replica");
  printf("\n");
}

static void
remember_inode(struct ext2stat *st)
{
  if(st->inum >= visited_cap){
    fprintf(2, "ext2check: inode %d out of range while recording metadata\n",
            st->inum);
    total_errors++;
    return;
  }

  if(!seen_inodes[st->inum]){
    seen_inodes[st->inum] = 1;
    declared_links[st->inum] = st->nlink;
    inode_is_dir[st->inum] = isdir(st);
    return;
  }

  if(declared_links[st->inum] != st->nlink){
    fprintf(2, "ext2check: inode %d nlink changed during scan (%d -> %d)\n",
            st->inum, declared_links[st->inum], st->nlink);
    total_errors++;
  }
}

static int
joinpath(char *buf, int bufsz, const char *dir, const char *name)
{
  int dirlen, namelen;

  dirlen = strlen(dir);
  namelen = strlen(name);
  if(strcmp(dir, "/") == 0){
    if(1 + namelen + 1 > bufsz)
      return -1;
    buf[0] = '/';
    memmove(buf + 1, name, namelen);
    buf[1 + namelen] = 0;
    return 0;
  }

  if(dirlen + 1 + namelen + 1 > bufsz)
    return -1;
  memmove(buf, dir, dirlen);
  buf[dirlen] = '/';
  memmove(buf + dirlen + 1, name, namelen);
  buf[dirlen + 1 + namelen] = 0;
  return 0;
}

static void
check_dir(char *image, char *path, uint inum, uint parentinum)
{
  struct ext2dirent *ents;
  struct ext2stat st;
  char *child;
  uint off;
  int n, saw_dot, saw_dotdot;

  ents = malloc(sizeof(*ents) * CHECK_MAX_ENTS);
  child = malloc(CHECK_PATH_MAX);
  if(ents == 0 || child == 0){
    fprintf(2, "ext2check: cannot allocate directory scan buffers at %s\n", path);
    total_errors++;
    free(ents);
    free(child);
    return;
  }

  if(inum >= visited_cap){
    fprintf(2, "ext2check: inode %d out of range at %s\n", inum, path);
    total_errors++;
    goto out;
  }
  if(visited_dirs[inum]){
    fprintf(2, "ext2check: directory loop or duplicate visit at %s (inum=%d)\n", path, inum);
    total_errors++;
    goto out;
  }
  visited_dirs[inum] = 1;
  total_dirs++;

  off = 0;
  saw_dot = 0;
  saw_dotdot = 0;
  while((n = ext2readdirat(image, path, ents, CHECK_MAX_ENTS, &off)) > 0){
    for(int i = 0; i < n; i++){
      if(joinpath(child, CHECK_PATH_MAX, path, ents[i].name) < 0){
        fprintf(2, "ext2check: path too long under %s/%s\n", path, ents[i].name);
        total_errors++;
        continue;
      }
      if(ext2stat(image, child, &st) < 0){
        fprintf(2, "ext2check: cannot stat %s\n", child);
        total_errors++;
        continue;
      }
      if(ents[i].file_type == 0)
        dirent_unknown_entries++;
      else
        dirent_typed_entries++;
      if(strcmp(ents[i].name, ".") == 0 || strcmp(ents[i].name, "..") == 0){
        if(ents[i].file_type != 0 && ents[i].file_type != 2)
          dirent_filetype_mismatches++;
      } else if(ents[i].file_type != 0 && ents[i].file_type != st.file_type){
        dirent_filetype_mismatches++;
      }
      remember_inode(&st);
      actual_links[st.inum]++;
      if(st.file_type == 1 && st.size > max_regular_file_size)
        max_regular_file_size = st.size;

      if(strcmp(ents[i].name, ".") == 0){
        saw_dot = 1;
        if(st.inum != inum){
          fprintf(2, "ext2check: '.' inode mismatch at %s (got %d expected %d)\n",
                  path, st.inum, inum);
          total_errors++;
        }
        continue;
      }

      if(strcmp(ents[i].name, "..") == 0){
        saw_dotdot = 1;
        if(st.inum != parentinum){
          fprintf(2, "ext2check: '..' inode mismatch at %s (got %d expected %d)\n",
                  path, st.inum, parentinum);
          total_errors++;
        }
        continue;
      }

      if(isdir(&st))
        check_dir(image, child, st.inum, inum);
      else
        total_files++;
    }
  }

  if(n < 0){
    fprintf(2, "ext2check: readdir failed at %s\n", path);
    total_errors++;
  }
  if(!saw_dot){
    fprintf(2, "ext2check: missing '.' at %s\n", path);
    total_errors++;
  }
  if(!saw_dotdot){
    fprintf(2, "ext2check: missing '..' at %s\n", path);
    total_errors++;
  }

out:
  free(ents);
  free(child);
}

int
main(int argc, char *argv[])
{
  struct ext2sbinfo sb;
  struct ext2scaninfo scan;
  struct ext2blockscaninfo blockscan;
  struct ext2stat st;
  struct ext2stat st_by_inum;
  struct ext2stat parentst;
  struct ext2stat unreachable_st;
  struct ext2stat reserved_st;
  uint inums[CHECK_MAX_INUMS];
  uint nextinum;
  uint root_parent_inum;
  char *image = "/ext2.img";
  char *root = "/";
  char parentpath[CHECK_PATH_MAX];
  int exitcode = 0;
  int check_global;
  int reserved_allocated = 0;
  int reserved_zero_mode = 0;
  int reserved_live = 0;
  int reserved_free = 0;
  int root_role_ok = 1;
  int resize_role_ok = 1;
  int journal_role_ok = 1;
  int exclude_role_ok = 1;
  int replica_role_ok = 1;
  int exclude_feature_on = 0;
  int replica_feature_on = 0;
  int reserved_role_mismatches = 0;
  int filetype_check = 0;
  int large_file_check = 0;
  int dir_index_check = 2;
  int ext_attr_check = 2;
  int sparse_super_check = 0;
  int feature_consistency_mismatches = 0;

  if(argc == 2)
    root = argv[1];
  else if(argc == 3){
    image = argv[1];
    root = argv[2];
  } else if(argc > 3){
    fprintf(2, "usage: ext2check [image] [root]\n");
    exit(1);
  }

  if(ext2sbinfo(image, &sb) < 0){
    fprintf(2, "ext2check: cannot read superblock from %s\n", image);
    exit(1);
  }
  if(ext2scanmeta(image, &scan) < 0){
    fprintf(2, "ext2check: cannot scan metadata from %s\n", image);
    exit(1);
  }
  if(ext2scanblocks(image, &blockscan) < 0){
    fprintf(2, "ext2check: cannot scan block references from %s\n", image);
    exit(1);
  }
  if(ext2stat(image, root, &st) < 0){
    fprintf(2, "ext2check: cannot stat root %s\n", root);
    exit(1);
  }
  if(ext2istat(image, st.inum, &st_by_inum) < 0){
    fprintf(2, "ext2check: cannot stat root inode %d by inum\n", st.inum);
    exit(1);
  }
  if(st_by_inum.inum != st.inum || st_by_inum.mode != st.mode ||
     st_by_inum.nlink != st.nlink || st_by_inum.size != st.size ||
     st_by_inum.file_type != st.file_type){
    fprintf(2, "ext2check: root path/inum stat mismatch at inode %d\n", st.inum);
    exit(1);
  }

  printf("ext2check: image=%s root=%s block=%d blocks=%d free_blocks=%d inodes=%d free_inodes=%d groups=%d state=0x%x clean=%s errors=%s\n",
         image, root, sb.block_size, sb.blocks_count, sb.free_blocks_count,
         sb.inodes_count, sb.free_inodes_count, sb.groups_count, sb.state,
         sb.clean ? "yes" : "no", sb.had_errors ? "yes" : "no");
  printf("ext2check: features compat=0x%x incompat=0x%x ro_compat=0x%x resize_inode=%s journal=%s ext_attr=%s\n",
         sb.feature_compat, sb.feature_incompat, sb.feature_ro_compat,
         feature_flag_name((sb.feature_compat & EXT2_FEATURE_COMPAT_RESIZE_INO) != 0),
         feature_flag_name((sb.feature_compat & EXT2_FEATURE_COMPAT_HAS_JOURNAL) != 0),
         feature_flag_name((sb.feature_compat & EXT2_FEATURE_COMPAT_EXT_ATTR) != 0));
  print_compat_feature_names(sb.feature_compat);
  print_incompat_feature_names(sb.feature_incompat);
  print_ro_compat_feature_names(sb.feature_ro_compat);
  printf("ext2check: metadata sb_blocks=%d gd_blocks=%d bitmap_blocks=%d sb_inodes=%d gd_inodes=%d bitmap_inodes=%d gd_dirs=%d actual_dirs=%d block_groups_bad=%d first_block_bad=%d inode_groups_bad=%d first_inode_bad=%d dir_groups_bad=%d first_dir_bad=%d\n",
         scan.sb_free_blocks_count, scan.gd_free_blocks_count, scan.bitmap_free_blocks_count,
         scan.sb_free_inodes_count, scan.gd_free_inodes_count, scan.bitmap_free_inodes_count,
         scan.gd_used_dirs_count, scan.actual_used_dirs_count,
         scan.block_group_mismatches,
         scan.first_bad_block_group == sb.groups_count ? -1 : scan.first_bad_block_group,
         scan.inode_group_mismatches,
         scan.first_bad_inode_group == sb.groups_count ? -1 : scan.first_bad_inode_group,
         scan.dir_group_mismatches,
         scan.first_bad_dir_group == sb.groups_count ? -1 : scan.first_bad_dir_group);
  printf("ext2check: blocks inodes=%d data=%d tree=%d dup=%d invalid=%d free_bitmap=%d zero_mode=%d\n",
         blockscan.allocated_inodes, blockscan.referenced_data_blocks,
         blockscan.referenced_tree_blocks, blockscan.duplicate_block_refs,
         blockscan.invalid_block_refs, blockscan.free_bitmap_refs,
         blockscan.zero_mode_inodes);
  printf("ext2check: block_firsts dup=%d invalid=%d free_bitmap=%d\n",
         blockscan.first_duplicate_block == 0xFFFFFFFF ? -1 : blockscan.first_duplicate_block,
         blockscan.first_invalid_block == 0xFFFFFFFF ? -1 : blockscan.first_invalid_block,
         blockscan.first_free_bitmap_block == 0xFFFFFFFF ? -1 : blockscan.first_free_bitmap_block);
  printf("ext2check: block_first_inums dup=%d invalid=%d free_bitmap=%d\n",
         blockscan.first_duplicate_inum == 0 ? -1 : blockscan.first_duplicate_inum,
         blockscan.first_invalid_inum == 0 ? -1 : blockscan.first_invalid_inum,
         blockscan.first_free_bitmap_inum == 0 ? -1 : blockscan.first_free_bitmap_inum);
  printf("ext2check: block_dup_pair prev=%d current=%d\n",
         blockscan.first_duplicate_prev_inum == 0 ? -1 : blockscan.first_duplicate_prev_inum,
         blockscan.first_duplicate_inum == 0 ? -1 : blockscan.first_duplicate_inum);

  check_global = strcmp(root, "/") == 0;
  visited_cap = sb.inodes_count + 1;
  visited_dirs = malloc(visited_cap);
  seen_inodes = malloc(visited_cap);
  allocated_inodes = malloc(visited_cap);
  reserved_states = malloc(sb.first_ino > 0 ? sb.first_ino : 1);
  reserved_file_types = malloc(sb.first_ino > 0 ? sb.first_ino : 1);
  actual_links = malloc(visited_cap * sizeof(uint));
  declared_links = malloc(visited_cap * sizeof(ushort));
  inode_is_dir = malloc(visited_cap);
  if(visited_dirs == 0 || seen_inodes == 0 || allocated_inodes == 0 ||
     reserved_states == 0 ||
     reserved_file_types == 0 ||
     actual_links == 0 ||
     declared_links == 0 || inode_is_dir == 0){
    fprintf(2, "ext2check: cannot allocate scan state\n");
    free(visited_dirs);
    free(seen_inodes);
    free(allocated_inodes);
    free(reserved_states);
    free(reserved_file_types);
    free(actual_links);
    free(declared_links);
    free(inode_is_dir);
    exit(1);
  }
  memset(visited_dirs, 0, visited_cap);
  memset(seen_inodes, 0, visited_cap);
  memset(allocated_inodes, 0, visited_cap);
  memset(reserved_states, 0, sb.first_ino > 0 ? sb.first_ino : 1);
  memset(reserved_file_types, 0, sb.first_ino > 0 ? sb.first_ino : 1);
  memset(actual_links, 0, visited_cap * sizeof(uint));
  memset(declared_links, 0, visited_cap * sizeof(ushort));
  memset(inode_is_dir, 0, visited_cap);

  if(!isdir(&st)){
    fprintf(2, "ext2check: %s is not a directory\n", root);
    free(visited_dirs);
    free(seen_inodes);
    free(allocated_inodes);
    free(reserved_states);
    free(reserved_file_types);
    free(actual_links);
    free(declared_links);
    free(inode_is_dir);
    exit(1);
  }

  remember_inode(&st);
  root_parent_inum = st.inum;
  if(!check_global){
    if(joinpath(parentpath, sizeof(parentpath), root, "..") < 0 ||
       ext2stat(image, parentpath, &parentst) < 0){
      fprintf(2, "ext2check: cannot stat parent of %s\n", root);
      total_errors++;
    } else {
      root_parent_inum = parentst.inum;
    }
  }
  check_dir(image, root, st.inum, root_parent_inum);
  if(check_global){
    nextinum = 1;
    while(1){
      int n = ext2allocinodes(image, inums, CHECK_MAX_INUMS, &nextinum);
      if(n < 0){
        fprintf(2, "ext2check: allocated inode scan failed\n");
        total_errors++;
        break;
      }
      if(n == 0)
        break;
      for(int i = 0; i < n; i++){
        if(inums[i] < visited_cap){
          allocated_inodes[inums[i]] = 1;
        }
      }
    }
    for(uint inum = 1; inum < sb.first_ino && inum < visited_cap; inum++){
      if(!allocated_inodes[inum]){
        reserved_free++;
        reserved_states[inum] = 1;
        continue;
      }
      reserved_allocated++;
      if(ext2istat(image, inum, &reserved_st) < 0){
        fprintf(2, "ext2check: cannot stat reserved inode %d\n", inum);
        total_errors++;
        continue;
      }
      if(reserved_st.mode == 0){
        reserved_zero_mode++;
        reserved_states[inum] = 2;
        if(zero_mode_reserved_sample_count < CHECK_ZERO_MODE_RESERVED_SAMPLES)
          zero_mode_reserved_samples[zero_mode_reserved_sample_count++] = inum;
      } else {
        reserved_live++;
        reserved_states[inum] = 3;
        reserved_file_types[inum] = reserved_st.file_type;
        if(reserved_live_sample_count < CHECK_RESERVED_LIVE_SAMPLES){
          reserved_live_samples[reserved_live_sample_count++] = inum;
          reserved_live_file_types[reserved_live_sample_count - 1] = reserved_st.file_type;
        }
      }
    }
    for(uint inum = sb.first_ino; inum < visited_cap; inum++){
      if(!allocated_inodes[inum])
        continue;
      if(!seen_inodes[inum]){
        if(ext2istat(image, inum, &unreachable_st) < 0){
          fprintf(2, "ext2check: cannot stat unreachable inode %d\n", inum);
          total_errors++;
          continue;
        }
        if(isdir(&unreachable_st))
          total_unreachable_dirs++;
        else if(unreachable_st.file_type == 1)
          total_unreachable_files++;
        else
          total_unreachable_other++;
        if(total_unreachable_inodes < 8){
          fprintf(2,
                  "ext2check: unreachable allocated inode %d type=%s size=%d nlink=%d\n",
                  inum,
                  isdir(&unreachable_st) ? "dir" :
                  file_type_name(unreachable_st.file_type),
                  unreachable_st.size, unreachable_st.nlink);
        }
        total_unreachable_inodes++;
      }
    }
  }
  if(check_global){
    for(uint inum = 1; inum < visited_cap; inum++){
      if(!seen_inodes[inum])
        continue;
      if(actual_links[inum] != declared_links[inum]){
        fprintf(2,
                "ext2check: inode %d link mismatch (actual=%d declared=%d type=%s)\n",
                inum, actual_links[inum], declared_links[inum],
                inode_is_dir[inum] ? "dir" : "file");
        total_link_mismatches++;
      }
    }
  }
  printf("ext2check: dirs=%d files=%d errors=%d\n",
         total_dirs, total_files, total_errors);
  if(check_global)
    printf("ext2check: link_mismatches=%d\n", total_link_mismatches);
  else
    printf("ext2check: link_mismatches=skipped(root=%s)\n", root);
  if(check_global)
    printf("ext2check: unreachable_inodes=%d files=%d dirs=%d other=%d\n",
           total_unreachable_inodes, total_unreachable_files,
           total_unreachable_dirs, total_unreachable_other);
  else
    printf("ext2check: unreachable_inodes=skipped(root=%s)\n", root);
  if(check_global)
    printf("ext2check: zero_mode_reserved=%d zero_mode_unexpected=%d\n",
           blockscan.zero_mode_reserved, blockscan.zero_mode_unexpected);
  else
    printf("ext2check: zero_mode_breakdown=skipped(root=%s)\n", root);
  if(check_global)
    printf("ext2check: zero_mode_firsts reserved=%d unexpected=%d\n",
           blockscan.first_zero_mode_reserved_inum == 0 ? -1 : blockscan.first_zero_mode_reserved_inum,
           blockscan.first_zero_mode_unexpected_inum == 0 ? -1 : blockscan.first_zero_mode_unexpected_inum);
  else
    printf("ext2check: zero_mode_firsts=skipped(root=%s)\n", root);
  if(check_global)
    printf("ext2check: reserved_inode_summary allocated=%d zero=%d live=%d free=%d first_ino=%d\n",
           reserved_allocated, reserved_zero_mode, reserved_live, reserved_free, sb.first_ino);
  else
    printf("ext2check: reserved_inode_summary=skipped(root=%s)\n", root);
  if(check_global)
    printf("ext2check: reserved_feature_roles resize_inode=%s journal=%s exclude=%s replica=%s\n",
           feature_flag_name((sb.feature_compat & EXT2_FEATURE_COMPAT_RESIZE_INO) != 0),
           feature_flag_name((sb.feature_compat & EXT2_FEATURE_COMPAT_HAS_JOURNAL) != 0),
           feature_flag_name((sb.feature_compat & (EXT2_FEATURE_COMPAT_EXCLUDE_INO |
                                                   EXT2_FEATURE_COMPAT_EXCLUDE_BMAP)) != 0 ||
                             (sb.feature_ro_compat & EXT2_FEATURE_RO_COMPAT_HAS_SNAPSHOT) != 0),
           feature_flag_name((sb.feature_ro_compat & EXT2_FEATURE_RO_COMPAT_REPLICA) != 0));
  else
    printf("ext2check: reserved_feature_roles=skipped(root=%s)\n", root);
  if(check_global){
    exclude_feature_on =
      (sb.feature_compat & (EXT2_FEATURE_COMPAT_EXCLUDE_INO |
                            EXT2_FEATURE_COMPAT_EXCLUDE_BMAP)) != 0 ||
      (sb.feature_ro_compat & EXT2_FEATURE_RO_COMPAT_HAS_SNAPSHOT) != 0;
    replica_feature_on =
      (sb.feature_ro_compat & EXT2_FEATURE_RO_COMPAT_REPLICA) != 0;
    root_role_ok = reserved_states[2] == 3 && reserved_file_types[2] == 2;
    if((sb.feature_compat & EXT2_FEATURE_COMPAT_RESIZE_INO) != 0)
      resize_role_ok = reserved_states[7] == 3 && reserved_file_types[7] == 1;
    else
      resize_role_ok = reserved_states[7] != 3;
    if((sb.feature_compat & EXT2_FEATURE_COMPAT_HAS_JOURNAL) != 0)
      journal_role_ok = reserved_states[8] == 3 && reserved_file_types[8] == 1;
    else
      journal_role_ok = reserved_states[8] != 3;
    if(exclude_feature_on)
      exclude_role_ok = reserved_states[9] == 3 && reserved_file_types[9] == 1;
    else
      exclude_role_ok = reserved_states[9] != 3;
    if(replica_feature_on)
      replica_role_ok = reserved_states[10] == 3 && reserved_file_types[10] == 1;
    else
      replica_role_ok = reserved_states[10] != 3;
    reserved_role_mismatches =
      (root_role_ok ? 0 : 1) +
      (resize_role_ok ? 0 : 1) +
      (journal_role_ok ? 0 : 1) +
      (exclude_role_ok ? 0 : 1) +
      (replica_role_ok ? 0 : 1);
    if((sb.feature_incompat & EXT2_FEATURE_INCOMPAT_FILETYPE) != 0)
      filetype_check = (dirent_unknown_entries == 0 && dirent_filetype_mismatches == 0) ? 0 : 1;
    else
      filetype_check = (dirent_typed_entries == 0) ? 0 : 1;
    if((max_regular_file_size > 0x7fffffffU) &&
       (sb.feature_ro_compat & EXT2_FEATURE_RO_COMPAT_LARGE_FILE) == 0)
      large_file_check = 1;
    else
      large_file_check = 0;
    if(sb.groups_count <= 1)
      sparse_super_check = 3;
    else
      sparse_super_check =
        ((sb.feature_ro_compat & EXT2_FEATURE_RO_COMPAT_SPARSE_SUPER) != 0) ? 2 : 2;
    feature_consistency_mismatches =
      reserved_role_mismatches +
      (filetype_check == 1 ? 1 : 0) +
      (large_file_check == 1 ? 1 : 0) +
      (dir_index_check == 1 ? 1 : 0) +
      (ext_attr_check == 1 ? 1 : 0) +
      (sparse_super_check == 1 ? 1 : 0);
    printf("ext2check: reserved_role_checks root=%s resize_inode=%s journal=%s exclude=%s replica=%s mismatches=%d\n",
           check_status_name(root_role_ok),
           check_status_name(resize_role_ok),
           check_status_name(journal_role_ok),
           check_status_name(exclude_role_ok),
           check_status_name(replica_role_ok),
           reserved_role_mismatches);
    printf("ext2check: feature_consistency filetype=%s large_file=%s dir_index=%s ext_attr=%s sparse_super=%s mismatches=%d\n",
           feature_check_label(filetype_check),
           feature_check_label(large_file_check),
           feature_check_label(dir_index_check),
           feature_check_label(ext_attr_check),
           feature_check_label(sparse_super_check),
           feature_consistency_mismatches);
    printf("ext2check: feature_consistency_detail typed_dirents=%d unknown_dirents=%d filetype_mismatches=%d max_regular=%d\n",
           dirent_typed_entries, dirent_unknown_entries,
           dirent_filetype_mismatches, max_regular_file_size);
  } else {
    printf("ext2check: reserved_role_checks=skipped(root=%s)\n", root);
    printf("ext2check: feature_consistency=skipped(root=%s)\n", root);
    printf("ext2check: feature_consistency_detail=skipped(root=%s)\n", root);
  }
  if(check_global){
    printf("ext2check: reserved_inode_states");
    for(uint inum = 1; inum < sb.first_ino && inum < CHECK_RESERVED_STATE_MAX; inum++)
      printf(" %d(%s)=%s", inum, reserved_inode_name(inum),
             reserved_inode_state_name(reserved_states[inum]));
    if(sb.first_ino > CHECK_RESERVED_STATE_MAX)
      printf(" ...");
    printf("\n");
  } else {
    printf("ext2check: reserved_inode_states=skipped(root=%s)\n", root);
  }
  if(check_global){
    printf("ext2check: zero_mode_reserved_samples");
    if(zero_mode_reserved_sample_count == 0){
      printf(" none");
    } else {
      for(int i = 0; i < zero_mode_reserved_sample_count; i++)
        printf(" %d(%s)", zero_mode_reserved_samples[i],
               reserved_inode_name(zero_mode_reserved_samples[i]));
    }
    printf("\n");
  } else {
    printf("ext2check: zero_mode_reserved_samples=skipped(root=%s)\n", root);
  }
  if(check_global){
    printf("ext2check: reserved_live_samples");
    if(reserved_live_sample_count == 0){
      printf(" none");
    } else {
      for(int i = 0; i < reserved_live_sample_count; i++)
        printf(" %d(%s:%s)", reserved_live_samples[i],
               reserved_inode_name(reserved_live_samples[i]),
               file_type_name(reserved_live_file_types[i]));
    }
    printf("\n");
  } else {
    printf("ext2check: reserved_live_samples=skipped(root=%s)\n", root);
  }

  if(!scan.sb_vs_gd_blocks_ok || !scan.sb_vs_gd_inodes_ok ||
     !scan.gd_vs_bitmap_blocks_ok || !scan.gd_vs_bitmap_inodes_ok ||
     !scan.gd_vs_actual_dirs_ok){
    fprintf(2, "ext2check: metadata count mismatch detected\n");
    exitcode = 1;
  }
  if(blockscan.duplicate_block_refs > 0 || blockscan.invalid_block_refs > 0 ||
     blockscan.free_bitmap_refs > 0){
    fprintf(2, "ext2check: block reference inconsistency detected\n");
    exitcode = 1;
  }
  if(blockscan.zero_mode_unexpected > 0)
    exitcode = 1;
  if(reserved_role_mismatches > 0)
    exitcode = 1;
  if(feature_consistency_mismatches > 0)
    exitcode = 1;
  if(!sb.clean || sb.had_errors || total_errors > 0 ||
     total_link_mismatches > 0 || total_unreachable_inodes > 0)
    exitcode = 1;
  free(visited_dirs);
  free(seen_inodes);
  free(allocated_inodes);
  free(reserved_states);
  free(reserved_file_types);
  free(actual_links);
  free(declared_links);
  free(inode_is_dir);
  exit(exitcode);
}
