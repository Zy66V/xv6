#include "kernel/types.h"
#include "kernel/ext2fs.h"
#include "user/user.h"

#define REPAIR_MAX_ENTS 12
#define REPAIR_PATH_MAX 256
#define REPAIR_NELEM(x) (sizeof(x) / sizeof((x)[0]))
#define REPAIR_MAX_BAD_PATHS 8

struct repairdetachcandidate {
  uint inum;
  ushort nlink;
  uchar file_type;
  uchar truncated;
  int npaths;
  char paths[REPAIR_MAX_BAD_PATHS][REPAIR_PATH_MAX];
};

static char *
yesno(int ok)
{
  return ok ? "yes" : "no";
}

static int
isdir(struct ext2stat *st)
{
  return (st->mode & 0xF000) == 0x4000;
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
                        struct repairdetachcandidate *cand)
{
  struct ext2dirent *ents;
  struct ext2stat st;
  char *child;
  uint off;
  int n;

  if(dirinum >= visited_cap || visited[dirinum])
    return 0;
  visited[dirinum] = 1;

  ents = malloc(sizeof(*ents) * REPAIR_MAX_ENTS);
  child = malloc(REPAIR_PATH_MAX);
  if(ents == 0 || child == 0){
    free(ents);
    free(child);
    return -1;
  }

  off = 0;
  while((n = ext2readdirat(image, path, ents, REPAIR_MAX_ENTS, &off)) > 0){
    for(int i = 0; i < n; i++){
      if(strcmp(ents[i].name, ".") == 0 || strcmp(ents[i].name, "..") == 0)
        continue;
      if(joinpath(child, REPAIR_PATH_MAX, path, ents[i].name) < 0)
        continue;
      if(ext2stat(image, child, &st) < 0)
        continue;
      if(st.inum == target){
        if(cand->npaths < REPAIR_MAX_BAD_PATHS)
          copystr(cand->paths[cand->npaths], child, REPAIR_PATH_MAX);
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
                                 struct repairdetachcandidate *cands, int maxcands)
{
  uint inums[2];
  int nfound;

  inums[0] = blockscan->first_invalid_inum;
  inums[1] = blockscan->first_duplicate_inum;
  nfound = 0;
  for(int i = 0; i < 2 && nfound < maxcands; i++){
    struct ext2stat st;
    int seen;

    if(inums[i] == 0)
      continue;
    seen = 0;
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
    if(cands[nfound].truncated || cands[nfound].npaths != st.nlink)
      continue;
    nfound++;
  }
  return nfound;
}

int
main(int argc, char *argv[])
{
  char *image = "/ext2.img";
  struct ext2sbinfo sb;
  struct ext2blockscaninfo blockscan;
  struct ext2repairinfo info;
  struct ext2treefixinfo tree;
  struct ext2treefixinfo posttree;
  struct ext2orphanfixinfo orphan;
  struct ext2blockfixinfo blockfix;
  struct ext2detachinfo detachinfo;
  struct repairdetachcandidate *detachcands;
  int repaired_fields;

  if(argc == 2)
    image = argv[1];
  else if(argc > 2){
    fprintf(2, "usage: ext2repair [image]\n");
    exit(1);
  }

  detachcands = malloc(sizeof(*detachcands) * 2);
  if(detachcands == 0){
    fprintf(2, "ext2repair: out of memory\n");
    exit(1);
  }

  if(ext2repairmeta(image, &info) < 0){
    fprintf(2, "ext2repair: repair failed\n");
    exit(1);
  }
  if(ext2repairtree(image, &tree) < 0){
    fprintf(2, "ext2repair: tree repair failed\n");
    exit(1);
  }
  if(ext2repairblocks(image, &blockfix) < 0){
    fprintf(2, "ext2repair: block-bitmap repair failed\n");
    exit(1);
  }
  if(ext2sbinfo(image, &sb) < 0 || ext2scanblocks(image, &blockscan) < 0){
    fprintf(2, "ext2repair: cannot inspect block state before detach\n");
    exit(1);
  }
  for(int i = 0, ndetach = collect_reachable_bad_candidates(image, &sb, &blockscan,
                                                            detachcands,
                                                            2);
      i < ndetach; i++){
    for(int j = 0; j < detachcands[i].npaths; j++){
      if(ext2detach(image, detachcands[i].paths[j], &detachinfo) < 0){
        fprintf(2, "ext2repair: failed to detach bad reachable path %s\n",
                detachcands[i].paths[j]);
        exit(1);
      }
      printf("ext2repair: detached_bad_path path=%s inum=%d old_nlink=%d new_nlink=%d file_type=%d detached=%s became_orphan=%s sync_flushed=%d clean=%s errors=%s\n",
             detachcands[i].paths[j],
             detachinfo.inum,
             detachinfo.old_nlink,
             detachinfo.new_nlink,
             detachinfo.file_type,
             yesno(detachinfo.detached),
             yesno(detachinfo.became_orphan),
             detachinfo.sync_flushed,
             yesno(detachinfo.clean_after),
             yesno(detachinfo.had_errors_after));
    }
  }
  if(ext2repairorphans(image, &orphan) < 0){
    fprintf(2, "ext2repair: orphan repair failed\n");
    exit(1);
  }
  if(orphan.reattached_dirs > 0){
    if(ext2repairtree(image, &posttree) < 0){
      fprintf(2, "ext2repair: post-orphan tree repair failed\n");
      exit(1);
    }
  } else {
    memset(&posttree, 0, sizeof(posttree));
  }

  repaired_fields = info.repaired_superblock_fields
                  + info.repaired_group_block_fields
                  + info.repaired_group_inode_fields
                  + info.repaired_group_dir_fields;

  printf("ext2repair: image=%s repaired_fields=%d repaired_groups=%d sb_fields=%d gd_block_fields=%d gd_inode_fields=%d gd_dir_fields=%d error_marked=%s error_cleared=%s sync_flushed=%d clean=%s errors=%s\n",
         image, repaired_fields, info.repaired_groups,
         info.repaired_superblock_fields,
         info.repaired_group_block_fields,
         info.repaired_group_inode_fields,
         info.repaired_group_dir_fields,
         yesno(info.error_marked),
         yesno(info.error_cleared),
         info.sync_flushed,
         yesno(info.clean_after),
         yesno(info.had_errors_after));
  printf("ext2repair: before block_groups_bad=%d inode_groups_bad=%d dir_groups_bad=%d sb_blocks_ok=%s sb_inodes_ok=%s gd_blocks_ok=%s gd_inodes_ok=%s gd_dirs_ok=%s\n",
         info.before.block_group_mismatches,
         info.before.inode_group_mismatches,
         info.before.dir_group_mismatches,
         yesno(info.before.sb_vs_gd_blocks_ok),
         yesno(info.before.sb_vs_gd_inodes_ok),
         yesno(info.before.gd_vs_bitmap_blocks_ok),
         yesno(info.before.gd_vs_bitmap_inodes_ok),
         yesno(info.before.gd_vs_actual_dirs_ok));
  printf("ext2repair: after block_groups_bad=%d inode_groups_bad=%d dir_groups_bad=%d sb_blocks_ok=%s sb_inodes_ok=%s gd_blocks_ok=%s gd_inodes_ok=%s gd_dirs_ok=%s\n",
         info.after.block_group_mismatches,
         info.after.inode_group_mismatches,
         info.after.dir_group_mismatches,
         yesno(info.after.sb_vs_gd_blocks_ok),
         yesno(info.after.sb_vs_gd_inodes_ok),
         yesno(info.after.gd_vs_bitmap_blocks_ok),
         yesno(info.after.gd_vs_bitmap_inodes_ok),
         yesno(info.after.gd_vs_actual_dirs_ok));
  printf("ext2repair: tree dirs=%d dirents=%d repaired_filetypes=%d repaired_dot=%d repaired_dotdot=%d added_dot=%d added_dotdot=%d repaired_nlinks=%d skipped_unknown=%d revisit_skips=%d scan_errors=%d sync_flushed=%d clean=%s errors=%s\n",
         tree.dirs_scanned,
         tree.dirents_scanned,
         tree.repaired_dirent_file_types,
         tree.repaired_dot_inums,
         tree.repaired_dotdot_inums,
         tree.added_dot_entries,
         tree.added_dotdot_entries,
         tree.repaired_nlinks,
         tree.skipped_unknown_targets,
         tree.revisit_skips,
         tree.scan_errors,
         tree.sync_flushed,
         yesno(tree.clean_after),
         yesno(tree.had_errors_after));
  printf("ext2repair: block_bitmap referenced_data=%d referenced_tree=%d free_bitmap_before=%d repaired_block_bits=%d first_repaired_block=%d resynced_sb_fields=%d resynced_gd_block_fields=%d resynced_groups=%d duplicate=%d invalid=%d zero_mode_unexpected=%d repairable=%s sync_flushed=%d clean=%s errors=%s\n",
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
         blockfix.sync_flushed,
         yesno(blockfix.clean_after),
         yesno(blockfix.had_errors_after));
  printf("ext2repair: orphans dirs=%d dirents=%d reachable=%d unreachable_files=%d unreachable_dirs=%d unreachable_other=%d salvaged_bad_files=%d salvaged_bad_other=%d reclaimed_files=%d reclaimed_other=%d reclaimed_bytes=%d reclaimed_sectors=%d unique_data_blocks=%d unique_tree_blocks=%d skipped_dup=%d skipped_invalid=%d skipped_free_bitmap=%d reattached_dirs=%d created_lostfound=%d repaired_root_dot=%d repaired_root_dotdot=%d added_root_dot=%d added_root_dotdot=%d skipped_dirs=%d skipped_other=%d scan_errors=%d sync_flushed=%d clean=%s errors=%s\n",
         orphan.dirs_scanned,
         orphan.dirents_scanned,
         orphan.reachable_inodes,
         orphan.unreachable_files_found,
         orphan.unreachable_dirs_found,
         orphan.unreachable_other_found,
         orphan.salvaged_bad_files,
         orphan.salvaged_bad_other,
         orphan.reclaimed_files,
         orphan.reclaimed_other,
         orphan.reclaimed_bytes,
         orphan.reclaimed_sectors,
         orphan.reclaimed_unique_data_blocks,
         orphan.reclaimed_unique_tree_blocks,
         orphan.skipped_duplicate_block_refs,
         orphan.skipped_invalid_block_refs,
         orphan.skipped_free_bitmap_block_refs,
         orphan.reattached_dirs,
         orphan.created_lostfound,
         orphan.repaired_root_dot,
         orphan.repaired_root_dotdot,
         orphan.added_root_dot,
         orphan.added_root_dotdot,
         orphan.skipped_dirs,
         orphan.skipped_other,
         orphan.scan_errors,
         orphan.sync_flushed,
         yesno(orphan.clean_after),
         yesno(orphan.had_errors_after));
  if(orphan.reattached_dirs > 0){
    printf("ext2repair: post_orphan_tree dirs=%d dirents=%d repaired_filetypes=%d repaired_dot=%d repaired_dotdot=%d added_dot=%d added_dotdot=%d repaired_nlinks=%d skipped_unknown=%d revisit_skips=%d scan_errors=%d sync_flushed=%d clean=%s errors=%s\n",
           posttree.dirs_scanned,
           posttree.dirents_scanned,
           posttree.repaired_dirent_file_types,
           posttree.repaired_dot_inums,
           posttree.repaired_dotdot_inums,
           posttree.added_dot_entries,
           posttree.added_dotdot_entries,
           posttree.repaired_nlinks,
           posttree.skipped_unknown_targets,
           posttree.revisit_skips,
           posttree.scan_errors,
           posttree.sync_flushed,
           yesno(posttree.clean_after),
           yesno(posttree.had_errors_after));
  }
  exit(0);
}
