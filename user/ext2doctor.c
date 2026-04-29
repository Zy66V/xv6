#include "kernel/types.h"
#include "kernel/ext2fs.h"
#include "user/user.h"

#define DOCTOR_MAX_ENTS 12
#define DOCTOR_MAX_INUMS 64
#define DOCTOR_PATH_MAX 256
#define DOCTOR_NELEM(x) (sizeof(x) / sizeof((x)[0]))
#define DOCTOR_MAX_BAD_PATHS 8

#define EXT2_FEATURE_COMPAT_HAS_JOURNAL 0x0004
#define EXT2_FEATURE_COMPAT_EXT_ATTR    0x0008
#define EXT2_FEATURE_COMPAT_RESIZE_INO  0x0010
#define EXT2_FEATURE_COMPAT_DIR_INDEX   0x0020
#define EXT2_FEATURE_COMPAT_EXCLUDE_INO 0x0080
#define EXT2_FEATURE_COMPAT_EXCLUDE_BMAP 0x0100

#define EXT2_FEATURE_INCOMPAT_FILETYPE  0x0002

#define EXT2_FEATURE_RO_COMPAT_SPARSE_SUPER 0x0001
#define EXT2_FEATURE_RO_COMPAT_LARGE_FILE   0x0002
#define EXT2_FEATURE_RO_COMPAT_HAS_SNAPSHOT 0x0080
#define EXT2_FEATURE_RO_COMPAT_REPLICA      0x0800

enum doctor_mode {
  DOCTOR_RECOVER,
  DOCTOR_CHECK,
  DOCTOR_ACK,
  DOCTOR_QUARANTINE,
};

struct doctortreeinfo {
  uint dirs;
  uint files;
  uint errors;
  uint fatal_errors;
  uint dot_mismatches;
  uint dotdot_mismatches;
  uint missing_dot_entries;
  uint missing_dotdot_entries;
  uint link_mismatches;
  uint unreachable_inodes;
  uint unreachable_files;
  uint unreachable_dirs;
  uint unreachable_other;
  uint typed_dirents;
  uint unknown_dirents;
  uint filetype_mismatches;
  uint max_regular_file_size;
  uint reserved_role_mismatches;
  uint feature_consistency_mismatches;
};

struct doctororphaninfo {
  uint unreachable_files;
  uint unreachable_dirs;
  uint unreachable_other;
};

struct doctordetachcandidate {
  uint inum;
  ushort nlink;
  uchar file_type;
  uchar truncated;
  int npaths;
  char paths[DOCTOR_MAX_BAD_PATHS][DOCTOR_PATH_MAX];
};

static struct doctortreeinfo treeinfo;
static char *visited_dirs;
static char *seen_inodes;
static char *allocated_inodes;
static uint *actual_links;
static ushort *declared_links;
static uchar *reserved_states;
static uchar *reserved_file_types;
static uint visited_cap;

static char *
yesno(int ok)
{
  return ok ? "yes" : "no";
}

static void
copystr(char *dst, const char *src, int dstsz)
{
  int n;

  if(dstsz <= 0)
    return;
  n = strlen(src);
  if(n >= dstsz)
    n = dstsz - 1;
  memmove(dst, src, n);
  dst[n] = 0;
}

static char *
mode_name(enum doctor_mode mode)
{
  switch(mode){
  case DOCTOR_CHECK:
    return "check";
  case DOCTOR_ACK:
    return "ack";
  case DOCTOR_QUARANTINE:
    return "quarantine";
  default:
    return "recover";
  }
}

static int
parse_mode(const char *arg, enum doctor_mode *mode)
{
  if(strcmp(arg, "recover") == 0){
    *mode = DOCTOR_RECOVER;
    return 0;
  }
  if(strcmp(arg, "check") == 0){
    *mode = DOCTOR_CHECK;
    return 0;
  }
  if(strcmp(arg, "ack") == 0){
    *mode = DOCTOR_ACK;
    return 0;
  }
  if(strcmp(arg, "quarantine") == 0){
    *mode = DOCTOR_QUARANTINE;
    return 0;
  }
  return -1;
}

static int
isdir(struct ext2stat *st)
{
  return (st->mode & 0xF000) == 0x4000;
}

static int
metadata_bad(struct ext2scaninfo *scan)
{
  return !scan->sb_vs_gd_blocks_ok || !scan->sb_vs_gd_inodes_ok ||
         !scan->gd_vs_bitmap_blocks_ok || !scan->gd_vs_bitmap_inodes_ok ||
         !scan->gd_vs_actual_dirs_ok;
}

static int
block_structural_bad(struct ext2blockscaninfo *blockscan)
{
  return blockscan->duplicate_block_refs > 0 ||
         blockscan->invalid_block_refs > 0 ||
         blockscan->free_bitmap_refs > 0 ||
         blockscan->zero_mode_unexpected > 0;
}

static int
block_fixable_by_bitmap_repair(struct ext2blockscaninfo *blockscan)
{
  return blockscan->free_bitmap_refs > 0 &&
         blockscan->duplicate_block_refs == 0 &&
         blockscan->invalid_block_refs == 0 &&
         blockscan->zero_mode_unexpected == 0;
}

static int
tree_structural_bad(struct doctortreeinfo *tree)
{
  return tree->errors > 0 || tree->link_mismatches > 0 ||
         tree->unreachable_inodes > 0 ||
         tree->reserved_role_mismatches > 0 ||
         tree->feature_consistency_mismatches > 0;
}

static int
tree_fixable_by_safe_meta(struct ext2sbinfo *sb, struct doctortreeinfo *tree)
{
  int feature_on;

  feature_on = (sb->feature_incompat & EXT2_FEATURE_INCOMPAT_FILETYPE) != 0;
  if(tree->fatal_errors > 0 || tree->unreachable_inodes > 0 ||
     tree->reserved_role_mismatches > 0)
    return 0;
  if(tree->missing_dot_entries > 0 || tree->missing_dotdot_entries > 0 ||
     tree->dot_mismatches > 0 || tree->dotdot_mismatches > 0 ||
     tree->link_mismatches > 0)
    return 1;
  if(!feature_on)
    return 0;
  return tree->filetype_mismatches > 0 || tree->unknown_dirents > 0;
}

static int
tree_fixable_by_orphans(struct doctortreeinfo *tree)
{
  if(tree->fatal_errors > 0 || tree->missing_dot_entries > 0 ||
     tree->missing_dotdot_entries > 0 || tree->dot_mismatches > 0 ||
     tree->dotdot_mismatches > 0 ||
     tree->reserved_role_mismatches > 0 ||
     tree->feature_consistency_mismatches > 0)
    return 0;
  return tree->unreachable_files > 0 ||
         tree->unreachable_dirs > 0 ||
         tree->unreachable_other > 0;
}

static int
tree_fixable_by_bad_nondir_orphans(struct doctortreeinfo *tree)
{
  if(tree->fatal_errors > 0 || tree->missing_dot_entries > 0 ||
     tree->missing_dotdot_entries > 0 || tree->dot_mismatches > 0 ||
     tree->dotdot_mismatches > 0 || tree->link_mismatches > 0 ||
     tree->reserved_role_mismatches > 0 ||
     tree->feature_consistency_mismatches > 0)
    return 0;
  if(tree->unreachable_dirs > 0)
    return 0;
  return tree->unreachable_files > 0 || tree->unreachable_other > 0;
}

static int
tree_fixable_by_reachable_bad_nondirs(struct doctortreeinfo *tree)
{
  if(tree->fatal_errors > 0 || tree->missing_dot_entries > 0 ||
     tree->missing_dotdot_entries > 0 || tree->dot_mismatches > 0 ||
     tree->dotdot_mismatches > 0 || tree->link_mismatches > 0 ||
     tree->reserved_role_mismatches > 0 ||
     tree->feature_consistency_mismatches > 0)
    return 0;
  return 1;
}

static void
print_treefix(char *prefix, struct ext2treefixinfo *treefix)
{
  printf("%s dirs=%d dirents=%d filetypes=%d dot=%d dotdot=%d added_dot=%d added_dotdot=%d nlinks=%d skipped_unknown=%d revisit_skips=%d scan_errors=%d clean=%s errors=%s\n",
         prefix,
         treefix->dirs_scanned,
         treefix->dirents_scanned,
         treefix->repaired_dirent_file_types,
         treefix->repaired_dot_inums,
         treefix->repaired_dotdot_inums,
         treefix->added_dot_entries,
         treefix->added_dotdot_entries,
         treefix->repaired_nlinks,
         treefix->skipped_unknown_targets,
         treefix->revisit_skips,
         treefix->scan_errors,
         yesno(treefix->clean_after),
         yesno(treefix->had_errors_after));
}

static void
print_orphanfix(char *prefix, struct ext2orphanfixinfo *orphanfix)
{
  printf("%s dirs=%d dirents=%d reachable=%d unreachable_files=%d unreachable_dirs=%d unreachable_other=%d salvaged_bad_files=%d salvaged_bad_other=%d reclaimed_files=%d reclaimed_other=%d reclaimed_bytes=%d reclaimed_sectors=%d unique_data_blocks=%d unique_tree_blocks=%d skipped_dup=%d skipped_invalid=%d skipped_free_bitmap=%d reattached_dirs=%d created_lostfound=%d repaired_root_dot=%d repaired_root_dotdot=%d added_root_dot=%d added_root_dotdot=%d skipped_dirs=%d skipped_other=%d scan_errors=%d clean=%s errors=%s\n",
         prefix,
         orphanfix->dirs_scanned,
         orphanfix->dirents_scanned,
         orphanfix->reachable_inodes,
         orphanfix->unreachable_files_found,
         orphanfix->unreachable_dirs_found,
         orphanfix->unreachable_other_found,
         orphanfix->salvaged_bad_files,
         orphanfix->salvaged_bad_other,
         orphanfix->reclaimed_files,
         orphanfix->reclaimed_other,
         orphanfix->reclaimed_bytes,
         orphanfix->reclaimed_sectors,
         orphanfix->reclaimed_unique_data_blocks,
         orphanfix->reclaimed_unique_tree_blocks,
         orphanfix->skipped_duplicate_block_refs,
         orphanfix->skipped_invalid_block_refs,
         orphanfix->skipped_free_bitmap_block_refs,
         orphanfix->reattached_dirs,
         orphanfix->created_lostfound,
         orphanfix->repaired_root_dot,
         orphanfix->repaired_root_dotdot,
         orphanfix->added_root_dot,
         orphanfix->added_root_dotdot,
         orphanfix->skipped_dirs,
         orphanfix->skipped_other,
         orphanfix->scan_errors,
         yesno(orphanfix->clean_after),
         yesno(orphanfix->had_errors_after));
}

static void
print_detachfix(char *prefix, char *path, struct ext2detachinfo *detachinfo)
{
  printf("%s path=%s inum=%d old_nlink=%d new_nlink=%d file_type=%d detached=%s became_orphan=%s clean=%s errors=%s\n",
         prefix, path, detachinfo->inum, detachinfo->old_nlink,
         detachinfo->new_nlink, detachinfo->file_type,
         yesno(detachinfo->detached), yesno(detachinfo->became_orphan),
         yesno(detachinfo->clean_after), yesno(detachinfo->had_errors_after));
}

static void
print_detachskip(char *prefix, struct doctordetachcandidate *cand)
{
  printf("%s inum=%d file_type=%d nlink=%d found_paths=%d truncated=%s\n",
         prefix, cand->inum, cand->file_type, cand->nlink, cand->npaths,
         yesno(cand->truncated));
}

static int
load_state(char *image, struct ext2sbinfo *sb, struct ext2scaninfo *scan,
           struct ext2blockscaninfo *blockscan)
{
  if(ext2sbinfo(image, sb) < 0)
    return -1;
  if(ext2scanmeta(image, scan) < 0)
    return -1;
  if(ext2scanblocks(image, blockscan) < 0)
    return -1;
  return 0;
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

static int
collect_inode_paths_rec(char *image, char *path, uint dirinum, uint target,
                        char *visited, uint visited_cap,
                        struct doctordetachcandidate *cand)
{
  struct ext2dirent *ents;
  struct ext2stat st;
  char *child;
  uint off;
  int n;

  if(dirinum >= visited_cap || visited[dirinum])
    return 0;
  visited[dirinum] = 1;

  ents = malloc(sizeof(*ents) * DOCTOR_MAX_ENTS);
  child = malloc(DOCTOR_PATH_MAX);
  if(ents == 0 || child == 0){
    free(ents);
    free(child);
    return -1;
  }

  off = 0;
  while((n = ext2readdirat(image, path, ents, DOCTOR_MAX_ENTS, &off)) > 0){
    for(int i = 0; i < n; i++){
      if(strcmp(ents[i].name, ".") == 0 || strcmp(ents[i].name, "..") == 0)
        continue;
      if(joinpath(child, DOCTOR_PATH_MAX, path, ents[i].name) < 0)
        continue;
      if(ext2stat(image, child, &st) < 0)
        continue;
      if(st.inum == target){
        if(cand->npaths < DOCTOR_MAX_BAD_PATHS)
          copystr(cand->paths[cand->npaths], child, DOCTOR_PATH_MAX);
        else
          cand->truncated = 1;
        cand->npaths++;
        continue;
      }
      if(isdir(&st)){
        int r = collect_inode_paths_rec(image, child, st.inum, target, visited,
                                        visited_cap, cand);
        if(r < 0){
          free(ents);
          free(child);
          return r;
        }
      }
    }
  }

  free(ents);
  free(child);
  return n < 0 ? -1 : cand->npaths;
}

static int
collect_reachable_bad_candidates(char *image, struct ext2sbinfo *sb,
                                 struct ext2blockscaninfo *blockscan,
                                 struct doctordetachcandidate *cands, int maxcands)
{
  uint inums[2];
  int nfound = 0;

  inums[0] = blockscan->first_invalid_inum;
  inums[1] = blockscan->first_duplicate_inum;
  for(int i = 0; i < 2 && nfound < maxcands; i++){
    struct ext2stat st;
    int seen = 0;

    if(inums[i] == 0)
      continue;
    for(int j = 0; j < nfound; j++){
      if(cands[j].inum == inums[i]){
        seen = 1;
        break;
      }
    }
    if(seen)
      continue;
    if(ext2istat(image, inums[i], &st) < 0)
      continue;
    if(isdir(&st))
      continue;
    cands[nfound].inum = inums[i];
    cands[nfound].nlink = st.nlink;
    cands[nfound].file_type = st.file_type;
    cands[nfound].truncated = 0;
    cands[nfound].npaths = 0;
    {
      struct ext2stat root;
      char *visited;
      int r;

      if(ext2stat(image, "/", &root) < 0 || !isdir(&root))
        continue;
      if(root.inum == inums[i])
        continue;
      visited = malloc(sb->inodes_count + 1);
      if(visited == 0)
        continue;
      memset(visited, 0, sb->inodes_count + 1);
      r = collect_inode_paths_rec(image, "/", root.inum, inums[i], visited,
                                  sb->inodes_count + 1, &cands[nfound]);
      free(visited);
      if(r < 0)
        continue;
    }
    if(cands[nfound].npaths <= 0)
      continue;
    nfound++;
  }
  return nfound;
}

static void
remember_inode(struct ext2stat *st)
{
  if(st->inum >= visited_cap){
    treeinfo.errors++;
    return;
  }

  if(!seen_inodes[st->inum]){
    seen_inodes[st->inum] = 1;
    declared_links[st->inum] = st->nlink;
    return;
  }

  if(declared_links[st->inum] != st->nlink)
    treeinfo.errors++;
}

static void
scan_dir(char *image, char *path, uint inum, uint parentinum)
{
  struct ext2dirent *ents;
  struct ext2stat st;
  char *child;
  uint off;
  int n, saw_dot, saw_dotdot;

  ents = malloc(sizeof(*ents) * DOCTOR_MAX_ENTS);
  child = malloc(DOCTOR_PATH_MAX);
  if(ents == 0 || child == 0){
    treeinfo.errors++;
    treeinfo.fatal_errors++;
    free(ents);
    free(child);
    return;
  }

  if(inum >= visited_cap || visited_dirs[inum]){
    treeinfo.errors++;
    treeinfo.fatal_errors++;
    goto out;
  }
  visited_dirs[inum] = 1;
  treeinfo.dirs++;

  off = 0;
  saw_dot = 0;
  saw_dotdot = 0;
  while((n = ext2readdirat(image, path, ents, DOCTOR_MAX_ENTS, &off)) > 0){
    for(int i = 0; i < n; i++){
      if(joinpath(child, DOCTOR_PATH_MAX, path, ents[i].name) < 0){
        treeinfo.errors++;
        treeinfo.fatal_errors++;
        continue;
      }
      if(ext2stat(image, child, &st) < 0){
        treeinfo.errors++;
        treeinfo.fatal_errors++;
        continue;
      }

      if(ents[i].file_type == 0)
        treeinfo.unknown_dirents++;
      else
        treeinfo.typed_dirents++;

      if(strcmp(ents[i].name, ".") == 0 || strcmp(ents[i].name, "..") == 0){
        if(ents[i].file_type != 0 && ents[i].file_type != 2)
          treeinfo.filetype_mismatches++;
      } else if(ents[i].file_type != 0 && ents[i].file_type != st.file_type){
        treeinfo.filetype_mismatches++;
      }

      remember_inode(&st);
      if(st.inum < visited_cap)
        actual_links[st.inum]++;
      if(st.file_type == 1 && st.size > treeinfo.max_regular_file_size)
        treeinfo.max_regular_file_size = st.size;

      if(strcmp(ents[i].name, ".") == 0){
        saw_dot = 1;
        if(st.inum != inum){
          treeinfo.errors++;
          treeinfo.dot_mismatches++;
        }
        continue;
      }

      if(strcmp(ents[i].name, "..") == 0){
        saw_dotdot = 1;
        if(st.inum != parentinum){
          treeinfo.errors++;
          treeinfo.dotdot_mismatches++;
        }
        continue;
      }

      if(isdir(&st))
        scan_dir(image, child, st.inum, inum);
      else
        treeinfo.files++;
    }
  }

  if(n < 0)
    treeinfo.errors++;
  if(n < 0)
    treeinfo.fatal_errors++;
  if(!saw_dot){
    treeinfo.errors++;
    treeinfo.missing_dot_entries++;
  }
  if(!saw_dotdot){
    treeinfo.errors++;
    treeinfo.missing_dotdot_entries++;
  }

out:
  free(ents);
  free(child);
}

static void
scan_reserved_roles(char *image, struct ext2sbinfo *sb)
{
  int root_role_ok, resize_role_ok, journal_role_ok, exclude_role_ok, replica_role_ok;
  int exclude_feature_on, replica_feature_on;
  int filetype_check, large_file_check, dir_index_check, ext_attr_check, sparse_super_check;

  if(sb->first_ino == 0)
    return;

  reserved_states = malloc(sb->first_ino);
  reserved_file_types = malloc(sb->first_ino);
  if(reserved_states == 0 || reserved_file_types == 0){
    treeinfo.errors++;
    free(reserved_states);
    free(reserved_file_types);
    reserved_states = 0;
    reserved_file_types = 0;
    return;
  }
  memset(reserved_states, 0, sb->first_ino);
  memset(reserved_file_types, 0, sb->first_ino);

  for(uint inum = 1; inum < sb->first_ino && inum < visited_cap; inum++){
    struct ext2stat st;

    if(!allocated_inodes[inum]){
      reserved_states[inum] = 1;
      continue;
    }
    if(ext2istat(image, inum, &st) < 0){
      treeinfo.errors++;
      continue;
    }
    if(st.mode == 0){
      reserved_states[inum] = 2;
    } else {
      reserved_states[inum] = 3;
      reserved_file_types[inum] = st.file_type;
    }
  }

  exclude_feature_on =
    (sb->feature_compat & (EXT2_FEATURE_COMPAT_EXCLUDE_INO |
                           EXT2_FEATURE_COMPAT_EXCLUDE_BMAP)) != 0 ||
    (sb->feature_ro_compat & EXT2_FEATURE_RO_COMPAT_HAS_SNAPSHOT) != 0;
  replica_feature_on =
    (sb->feature_ro_compat & EXT2_FEATURE_RO_COMPAT_REPLICA) != 0;

  root_role_ok = reserved_states[2] == 3 && reserved_file_types[2] == 2;
  if((sb->feature_compat & EXT2_FEATURE_COMPAT_RESIZE_INO) != 0)
    resize_role_ok = reserved_states[7] == 3 && reserved_file_types[7] == 1;
  else
    resize_role_ok = reserved_states[7] != 3;
  if((sb->feature_compat & EXT2_FEATURE_COMPAT_HAS_JOURNAL) != 0)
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

  treeinfo.reserved_role_mismatches =
    (root_role_ok ? 0 : 1) +
    (resize_role_ok ? 0 : 1) +
    (journal_role_ok ? 0 : 1) +
    (exclude_role_ok ? 0 : 1) +
    (replica_role_ok ? 0 : 1);

  if((sb->feature_incompat & EXT2_FEATURE_INCOMPAT_FILETYPE) != 0)
    filetype_check = (treeinfo.unknown_dirents == 0 &&
                      treeinfo.filetype_mismatches == 0) ? 0 : 1;
  else
    filetype_check = (treeinfo.typed_dirents == 0) ? 0 : 1;
  if((treeinfo.max_regular_file_size > 0x7fffffffU) &&
     (sb->feature_ro_compat & EXT2_FEATURE_RO_COMPAT_LARGE_FILE) == 0)
    large_file_check = 1;
  else
    large_file_check = 0;
  dir_index_check = 2;
  ext_attr_check = 2;
  if(sb->groups_count <= 1)
    sparse_super_check = 3;
  else
    sparse_super_check = 2;

  treeinfo.feature_consistency_mismatches =
    treeinfo.reserved_role_mismatches +
    (filetype_check == 1 ? 1 : 0) +
    (large_file_check == 1 ? 1 : 0) +
    (dir_index_check == 1 ? 1 : 0) +
    (ext_attr_check == 1 ? 1 : 0) +
    (sparse_super_check == 1 ? 1 : 0);
}

static int
scan_tree(char *image, struct ext2sbinfo *sb, struct doctortreeinfo *out)
{
  struct ext2stat root;
  uint inums[DOCTOR_MAX_INUMS];
  uint nextinum;

  memset(&treeinfo, 0, sizeof(treeinfo));
  visited_cap = sb->inodes_count + 1;
  visited_dirs = malloc(visited_cap);
  seen_inodes = malloc(visited_cap);
  allocated_inodes = malloc(visited_cap);
  actual_links = malloc(visited_cap * sizeof(uint));
  declared_links = malloc(visited_cap * sizeof(ushort));
  if(visited_dirs == 0 || seen_inodes == 0 || allocated_inodes == 0 ||
     actual_links == 0 || declared_links == 0){
    free(visited_dirs);
    free(seen_inodes);
    free(allocated_inodes);
    free(actual_links);
    free(declared_links);
    return -1;
  }
  memset(visited_dirs, 0, visited_cap);
  memset(seen_inodes, 0, visited_cap);
  memset(allocated_inodes, 0, visited_cap);
  memset(actual_links, 0, visited_cap * sizeof(uint));
  memset(declared_links, 0, visited_cap * sizeof(ushort));
  reserved_states = 0;
  reserved_file_types = 0;

  if(ext2stat(image, "/", &root) < 0 || !isdir(&root)){
    free(visited_dirs);
    free(seen_inodes);
    free(allocated_inodes);
    free(actual_links);
    free(declared_links);
    return -1;
  }

  remember_inode(&root);
  scan_dir(image, "/", root.inum, root.inum);

  nextinum = 1;
  while(1){
    int n = ext2allocinodes(image, inums, DOCTOR_MAX_INUMS, &nextinum);
    if(n < 0){
      treeinfo.errors++;
      break;
    }
    if(n == 0)
      break;
    for(int i = 0; i < n; i++){
      if(inums[i] < visited_cap)
        allocated_inodes[inums[i]] = 1;
    }
  }

  for(uint inum = sb->first_ino; inum < visited_cap; inum++){
    struct ext2stat st;

    if(!allocated_inodes[inum] || seen_inodes[inum])
      continue;
    if(ext2istat(image, inum, &st) < 0){
      treeinfo.errors++;
      continue;
    }
    if(isdir(&st))
      treeinfo.unreachable_dirs++;
    else if(st.file_type == 1)
      treeinfo.unreachable_files++;
    else
      treeinfo.unreachable_other++;
    treeinfo.unreachable_inodes++;
  }

  for(uint inum = 1; inum < visited_cap; inum++){
    if(seen_inodes[inum] && actual_links[inum] != declared_links[inum])
      treeinfo.link_mismatches++;
  }

  scan_reserved_roles(image, sb);

  *out = treeinfo;
  free(visited_dirs);
  free(seen_inodes);
  free(allocated_inodes);
  free(actual_links);
  free(declared_links);
  free(reserved_states);
  free(reserved_file_types);
  return 0;
}

static void
print_summary(char *image, enum doctor_mode mode, struct ext2sbinfo *sb,
              struct ext2scaninfo *scan, struct ext2blockscaninfo *blockscan,
              struct doctortreeinfo *tree)
{
  printf("ext2doctor: mode=%s image=%s clean=%s errors=%s metadata_bad=%s block_bad=%s tree_bad=%s\n",
         mode_name(mode), image, yesno(sb->clean), yesno(sb->had_errors),
         yesno(metadata_bad(scan)), yesno(block_structural_bad(blockscan)),
         yesno(tree_structural_bad(tree)));
  printf("ext2doctor: tree dirs=%d files=%d errors=%d link_mismatches=%d unreachable=%d typed=%d unknown=%d filetype_mismatches=%d reserved_role_mismatches=%d feature_mismatches=%d\n",
         tree->dirs, tree->files, tree->errors, tree->link_mismatches,
         tree->unreachable_inodes, tree->typed_dirents, tree->unknown_dirents,
         tree->filetype_mismatches, tree->reserved_role_mismatches,
         tree->feature_consistency_mismatches);
  printf("ext2doctor: tree_detail fatal=%d dot=%d dotdot=%d missing_dot=%d missing_dotdot=%d\n",
         tree->fatal_errors, tree->dot_mismatches, tree->dotdot_mismatches,
         tree->missing_dot_entries, tree->missing_dotdot_entries);
}

int
main(int argc, char *argv[])
{
  char *image = "/ext2.img";
  struct ext2sbinfo sb;
  struct ext2scaninfo scan;
  struct ext2blockscaninfo blockscan;
  struct ext2repairinfo repair;
  struct ext2treefixinfo treefix;
  struct ext2orphanfixinfo orphanfix;
  struct ext2blockfixinfo blockfix;
  struct ext2detachinfo detachinfo;
  struct doctordetachcandidate *detachcands;
  struct doctortreeinfo tree;
  enum doctor_mode mode = DOCTOR_RECOVER;
  int bad_meta, bad_block, bad_tree;

  if(argc == 2){
    if(parse_mode(argv[1], &mode) < 0)
      image = argv[1];
  } else if(argc == 3){
    if(parse_mode(argv[1], &mode) < 0){
      fprintf(2, "usage: ext2doctor [check|recover|ack|quarantine] [image]\n");
      exit(1);
    }
    image = argv[2];
  } else if(argc > 3){
    fprintf(2, "usage: ext2doctor [check|recover|ack|quarantine] [image]\n");
    exit(1);
  }

  detachcands = malloc(sizeof(*detachcands) * 2);
  if(detachcands == 0){
    fprintf(2, "ext2doctor: out of memory\n");
    exit(1);
  }

  if(load_state(image, &sb, &scan, &blockscan) < 0){
    fprintf(2, "ext2doctor: cannot inspect %s\n", image);
    exit(1);
  }
  if(scan_tree(image, &sb, &tree) < 0){
    fprintf(2, "ext2doctor: cannot scan ext2 directory tree\n");
    exit(1);
  }

  bad_meta = metadata_bad(&scan);
  bad_block = block_structural_bad(&blockscan);
  bad_tree = tree_structural_bad(&tree);

  print_summary(image, mode, &sb, &scan, &blockscan, &tree);

  if(mode == DOCTOR_CHECK){
    if(bad_meta || bad_block || bad_tree || sb.had_errors || !sb.clean){
      fprintf(2, "ext2doctor: decision=unhealthy\n");
      exit(1);
    }
    printf("ext2doctor: decision=healthy\n");
    exit(0);
  }

  if(mode == DOCTOR_QUARANTINE){
    if(ext2seterror(image, 0) < 0){
      fprintf(2, "ext2doctor: failed to set error quarantine\n");
      exit(1);
    }
    printf("ext2doctor: decision=quarantined\n");
    exit(0);
  }

  if(bad_block && tree_fixable_by_reachable_bad_nondirs(&tree)){
    int ndetach = collect_reachable_bad_candidates(image, &sb, &blockscan,
                                                   detachcands, 2);
    for(int i = 0; i < ndetach; i++){
      if(detachcands[i].truncated || detachcands[i].npaths != detachcands[i].nlink){
        print_detachskip("ext2doctor: skipped bad reachable inode", &detachcands[i]);
        continue;
      }
      for(int j = 0; j < detachcands[i].npaths; j++){
        if(ext2detach(image, detachcands[i].paths[j], &detachinfo) < 0){
          fprintf(2, "ext2doctor: failed to detach bad reachable path %s\n",
                  detachcands[i].paths[j]);
          exit(1);
        }
        print_detachfix("ext2doctor: detached bad path", detachcands[i].paths[j],
                        &detachinfo);
      }
    }
    if(ndetach > 0){
      if(load_state(image, &sb, &scan, &blockscan) < 0 ||
         scan_tree(image, &sb, &tree) < 0){
        fprintf(2, "ext2doctor: cannot reload state after detach\n");
        exit(1);
      }
      bad_meta = metadata_bad(&scan);
      bad_block = block_structural_bad(&blockscan);
      bad_tree = tree_structural_bad(&tree);
      print_summary(image, mode, &sb, &scan, &blockscan, &tree);
    }
  }

  if(mode == DOCTOR_ACK){
    if(bad_meta || bad_block || bad_tree){
      fprintf(2, "ext2doctor: decision=refused-ack-unhealthy\n");
      exit(1);
    }
    if(sb.had_errors || !sb.clean){
      if(ext2seterror(image, 1) < 0){
        fprintf(2, "ext2doctor: failed to acknowledge clean state\n");
        exit(1);
      }
      if(load_state(image, &sb, &scan, &blockscan) < 0 ||
         scan_tree(image, &sb, &tree) < 0){
        fprintf(2, "ext2doctor: cannot reload state after acknowledge\n");
        exit(1);
      }
      print_summary(image, mode, &sb, &scan, &blockscan, &tree);
      printf("ext2doctor: decision=acknowledged\n");
      exit(0);
    }
    printf("ext2doctor: decision=already-healthy\n");
    exit(0);
  }

  if(bad_block && tree_fixable_by_safe_meta(&sb, &tree)){
    if(ext2repairtree(image, &treefix) < 0){
      fprintf(2, "ext2doctor: pre-detach tree repair failed\n");
      exit(1);
    }
    print_treefix("ext2doctor: repaired tree", &treefix);
    if(load_state(image, &sb, &scan, &blockscan) < 0 ||
       scan_tree(image, &sb, &tree) < 0){
      fprintf(2, "ext2doctor: cannot reload state after pre-detach tree repair\n");
      exit(1);
    }
    bad_meta = metadata_bad(&scan);
    bad_block = block_structural_bad(&blockscan);
    bad_tree = tree_structural_bad(&tree);
    print_summary(image, mode, &sb, &scan, &blockscan, &tree);
  }

  if(!bad_block && tree_fixable_by_safe_meta(&sb, &tree)){
    if(ext2repairtree(image, &treefix) < 0){
      fprintf(2, "ext2doctor: safe tree repair failed\n");
      exit(1);
    }
    print_treefix("ext2doctor: repaired tree", &treefix);
    if(load_state(image, &sb, &scan, &blockscan) < 0 ||
       scan_tree(image, &sb, &tree) < 0){
      fprintf(2, "ext2doctor: cannot reload state after tree repair\n");
      exit(1);
    }
    bad_meta = metadata_bad(&scan);
    bad_block = block_structural_bad(&blockscan);
    bad_tree = tree_structural_bad(&tree);
    print_summary(image, mode, &sb, &scan, &blockscan, &tree);
  }

  if(tree_fixable_by_bad_nondir_orphans(&tree)){
    if(ext2repairorphans(image, &orphanfix) < 0){
      fprintf(2, "ext2doctor: orphan reclaim failed\n");
      exit(1);
    }
    print_orphanfix("ext2doctor: repaired orphans", &orphanfix);
    if(load_state(image, &sb, &scan, &blockscan) < 0 ||
       scan_tree(image, &sb, &tree) < 0){
      fprintf(2, "ext2doctor: cannot reload state after orphan reclaim\n");
      exit(1);
    }
    bad_meta = metadata_bad(&scan);
    bad_block = block_structural_bad(&blockscan);
    bad_tree = tree_structural_bad(&tree);
    print_summary(image, mode, &sb, &scan, &blockscan, &tree);
  }

  if(block_fixable_by_bitmap_repair(&blockscan)){
    if(ext2repairblocks(image, &blockfix) < 0){
      fprintf(2, "ext2doctor: block-bitmap repair failed\n");
      exit(1);
    }
    printf("ext2doctor: repaired block_bitmap referenced_data=%d referenced_tree=%d free_bitmap_before=%d repaired_block_bits=%d first_repaired_block=%d resynced_sb_fields=%d resynced_gd_block_fields=%d resynced_groups=%d duplicate=%d invalid=%d zero_mode_unexpected=%d repairable=%s clean=%s errors=%s\n",
           blockfix.referenced_data_blocks,
           blockfix.referenced_tree_blocks,
           blockfix.free_bitmap_refs_before,
           blockfix.repaired_block_bits,
           blockfix.first_repaired_block == 0xFFFFFFFF ? -1 : blockfix.first_repaired_block,
           blockfix.resynced_superblock_fields,
           blockfix.resynced_group_block_fields,
           blockfix.resynced_groups,
           blockfix.duplicate_block_refs,
           blockfix.invalid_block_refs,
           blockfix.zero_mode_unexpected,
           yesno(blockfix.repairable),
           yesno(blockfix.clean_after),
           yesno(blockfix.had_errors_after));
    if(load_state(image, &sb, &scan, &blockscan) < 0 ||
       scan_tree(image, &sb, &tree) < 0){
      fprintf(2, "ext2doctor: cannot reload state after block-bitmap repair\n");
      exit(1);
    }
    bad_meta = metadata_bad(&scan);
    bad_block = block_structural_bad(&blockscan);
    bad_tree = tree_structural_bad(&tree);
    print_summary(image, mode, &sb, &scan, &blockscan, &tree);
  }

  if(!bad_block && tree_fixable_by_orphans(&tree)){
    if(ext2repairorphans(image, &orphanfix) < 0){
      fprintf(2, "ext2doctor: orphan reclaim failed\n");
      exit(1);
    }
    print_orphanfix("ext2doctor: repaired orphans", &orphanfix);
    if(orphanfix.reattached_dirs > 0){
      if(ext2repairtree(image, &treefix) < 0){
        fprintf(2, "ext2doctor: post-reattach tree repair failed\n");
        exit(1);
      }
      print_treefix("ext2doctor: post-orphan tree repair", &treefix);
    }
    if(load_state(image, &sb, &scan, &blockscan) < 0 ||
       scan_tree(image, &sb, &tree) < 0){
      fprintf(2, "ext2doctor: cannot reload state after orphan reclaim\n");
      exit(1);
    }
    bad_meta = metadata_bad(&scan);
    bad_block = block_structural_bad(&blockscan);
    bad_tree = tree_structural_bad(&tree);
    print_summary(image, mode, &sb, &scan, &blockscan, &tree);
  }

  if(bad_block || bad_tree){
    if(ext2seterror(image, 0) < 0){
      fprintf(2, "ext2doctor: failed to set error quarantine\n");
      exit(1);
    }
    fprintf(2, "ext2doctor: decision=quarantined-structural\n");
    exit(1);
  }

  if(bad_meta){
    if(ext2repairmeta(image, &repair) < 0){
      fprintf(2, "ext2doctor: metadata repair failed\n");
      exit(1);
    }
    printf("ext2doctor: repaired metadata fields=%d groups=%d clean=%s errors=%s\n",
           repair.repaired_superblock_fields +
           repair.repaired_group_block_fields +
           repair.repaired_group_inode_fields +
           repair.repaired_group_dir_fields,
           repair.repaired_groups,
           yesno(repair.clean_after), yesno(repair.had_errors_after));
    if(load_state(image, &sb, &scan, &blockscan) < 0 ||
       scan_tree(image, &sb, &tree) < 0){
      fprintf(2, "ext2doctor: cannot reload state after repair\n");
      exit(1);
    }
    bad_meta = metadata_bad(&scan);
    bad_block = block_structural_bad(&blockscan);
    bad_tree = tree_structural_bad(&tree);
    print_summary(image, mode, &sb, &scan, &blockscan, &tree);
    if(bad_block && tree_fixable_by_reachable_bad_nondirs(&tree)){
      int ndetach = collect_reachable_bad_candidates(image, &sb, &blockscan,
                                                     detachcands, 2);
      for(int i = 0; i < ndetach; i++){
        if(detachcands[i].truncated || detachcands[i].npaths != detachcands[i].nlink){
          print_detachskip("ext2doctor: skipped bad reachable inode", &detachcands[i]);
          continue;
        }
        for(int j = 0; j < detachcands[i].npaths; j++){
          if(ext2detach(image, detachcands[i].paths[j], &detachinfo) < 0){
            fprintf(2, "ext2doctor: failed to detach bad reachable path %s after metadata repair\n",
                    detachcands[i].paths[j]);
            exit(1);
          }
          print_detachfix("ext2doctor: detached bad path", detachcands[i].paths[j],
                          &detachinfo);
        }
      }
      if(ndetach > 0){
        if(load_state(image, &sb, &scan, &blockscan) < 0 ||
           scan_tree(image, &sb, &tree) < 0){
          fprintf(2, "ext2doctor: cannot reload state after detach\n");
          exit(1);
        }
        bad_meta = metadata_bad(&scan);
        bad_block = block_structural_bad(&blockscan);
        bad_tree = tree_structural_bad(&tree);
        print_summary(image, mode, &sb, &scan, &blockscan, &tree);
      }
    }
    if(bad_block && tree_fixable_by_safe_meta(&sb, &tree)){
      if(ext2repairtree(image, &treefix) < 0){
        fprintf(2, "ext2doctor: pre-detach tree repair failed after metadata repair\n");
        exit(1);
      }
      print_treefix("ext2doctor: repaired tree", &treefix);
      if(load_state(image, &sb, &scan, &blockscan) < 0 ||
         scan_tree(image, &sb, &tree) < 0){
        fprintf(2, "ext2doctor: cannot reload state after pre-detach tree repair\n");
        exit(1);
      }
      bad_meta = metadata_bad(&scan);
      bad_block = block_structural_bad(&blockscan);
      bad_tree = tree_structural_bad(&tree);
      print_summary(image, mode, &sb, &scan, &blockscan, &tree);
    }
    if(!bad_block && tree_fixable_by_safe_meta(&sb, &tree)){
      if(ext2repairtree(image, &treefix) < 0){
        fprintf(2, "ext2doctor: safe tree repair failed after metadata repair\n");
        exit(1);
      }
      print_treefix("ext2doctor: repaired tree", &treefix);
      if(load_state(image, &sb, &scan, &blockscan) < 0 ||
         scan_tree(image, &sb, &tree) < 0){
        fprintf(2, "ext2doctor: cannot reload state after tree repair\n");
        exit(1);
      }
      bad_meta = metadata_bad(&scan);
      bad_block = block_structural_bad(&blockscan);
      bad_tree = tree_structural_bad(&tree);
      print_summary(image, mode, &sb, &scan, &blockscan, &tree);
    }
    if(block_fixable_by_bitmap_repair(&blockscan)){
      if(ext2repairblocks(image, &blockfix) < 0){
        fprintf(2, "ext2doctor: block-bitmap repair failed after metadata repair\n");
        exit(1);
      }
      printf("ext2doctor: repaired block_bitmap referenced_data=%d referenced_tree=%d free_bitmap_before=%d repaired_block_bits=%d first_repaired_block=%d resynced_sb_fields=%d resynced_gd_block_fields=%d resynced_groups=%d duplicate=%d invalid=%d zero_mode_unexpected=%d repairable=%s clean=%s errors=%s\n",
             blockfix.referenced_data_blocks,
             blockfix.referenced_tree_blocks,
             blockfix.free_bitmap_refs_before,
             blockfix.repaired_block_bits,
             blockfix.first_repaired_block == 0xFFFFFFFF ? -1 : blockfix.first_repaired_block,
             blockfix.resynced_superblock_fields,
             blockfix.resynced_group_block_fields,
             blockfix.resynced_groups,
             blockfix.duplicate_block_refs,
             blockfix.invalid_block_refs,
             blockfix.zero_mode_unexpected,
             yesno(blockfix.repairable),
             yesno(blockfix.clean_after),
             yesno(blockfix.had_errors_after));
      if(load_state(image, &sb, &scan, &blockscan) < 0 ||
         scan_tree(image, &sb, &tree) < 0){
        fprintf(2, "ext2doctor: cannot reload state after block-bitmap repair\n");
        exit(1);
      }
      bad_meta = metadata_bad(&scan);
      bad_block = block_structural_bad(&blockscan);
      bad_tree = tree_structural_bad(&tree);
      print_summary(image, mode, &sb, &scan, &blockscan, &tree);
    }
    if(tree_fixable_by_bad_nondir_orphans(&tree)){
      if(ext2repairorphans(image, &orphanfix) < 0){
        fprintf(2, "ext2doctor: orphan reclaim failed after metadata repair\n");
        exit(1);
      }
      print_orphanfix("ext2doctor: repaired orphans", &orphanfix);
      if(load_state(image, &sb, &scan, &blockscan) < 0 ||
         scan_tree(image, &sb, &tree) < 0){
        fprintf(2, "ext2doctor: cannot reload state after orphan reclaim\n");
        exit(1);
      }
      bad_meta = metadata_bad(&scan);
      bad_block = block_structural_bad(&blockscan);
      bad_tree = tree_structural_bad(&tree);
      print_summary(image, mode, &sb, &scan, &blockscan, &tree);
    }
    if(!bad_block && tree_fixable_by_orphans(&tree)){
      if(ext2repairorphans(image, &orphanfix) < 0){
        fprintf(2, "ext2doctor: orphan reclaim failed after metadata repair\n");
        exit(1);
      }
      print_orphanfix("ext2doctor: repaired orphans", &orphanfix);
      if(orphanfix.reattached_dirs > 0){
        if(ext2repairtree(image, &treefix) < 0){
          fprintf(2, "ext2doctor: post-reattach tree repair failed\n");
          exit(1);
        }
        print_treefix("ext2doctor: post-orphan tree repair", &treefix);
      }
      if(load_state(image, &sb, &scan, &blockscan) < 0 ||
         scan_tree(image, &sb, &tree) < 0){
        fprintf(2, "ext2doctor: cannot reload state after orphan reclaim\n");
        exit(1);
      }
      bad_meta = metadata_bad(&scan);
      bad_block = block_structural_bad(&blockscan);
      bad_tree = tree_structural_bad(&tree);
      print_summary(image, mode, &sb, &scan, &blockscan, &tree);
    }
    if(bad_meta || bad_block || bad_tree){
      if(ext2seterror(image, 0) < 0){
        fprintf(2, "ext2doctor: repair incomplete and failed to set error quarantine\n");
        exit(1);
      }
      fprintf(2, "ext2doctor: decision=repair-incomplete-quarantined\n");
      exit(1);
    }
  }

  if(sb.had_errors || !sb.clean){
    if(ext2seterror(image, 1) < 0){
      fprintf(2, "ext2doctor: failed to acknowledge clean state\n");
      exit(1);
    }
    if(load_state(image, &sb, &scan, &blockscan) < 0 ||
       scan_tree(image, &sb, &tree) < 0){
      fprintf(2, "ext2doctor: cannot reload state after acknowledge\n");
      exit(1);
    }
    print_summary(image, mode, &sb, &scan, &blockscan, &tree);
    printf("ext2doctor: acknowledged healthy on-disk state clean=%s errors=%s\n",
           yesno(sb.clean), yesno(sb.had_errors));
  }

  if(metadata_bad(&scan) || block_structural_bad(&blockscan) ||
     tree_structural_bad(&tree) || sb.had_errors || !sb.clean){
    fprintf(2, "ext2doctor: decision=still-unhealthy\n");
    exit(1);
  }

  printf("ext2doctor: decision=healthy\n");
  printf("ext2doctor: filesystem healthy, no further action needed\n");
  exit(0);
}
