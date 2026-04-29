#include "kernel/types.h"
#include "kernel/ext2fs.h"
#include "user/user.h"

static char *
yesno(int ok)
{
  return ok ? "yes" : "no";
}

int
main(int argc, char *argv[])
{
  char *image = "/ext2.img";
  struct ext2orphanfixinfo info;
  struct ext2treefixinfo posttree;

  if(argc == 2)
    image = argv[1];
  else if(argc > 2){
    fprintf(2, "usage: ext2orphfix [image]\n");
    exit(1);
  }

  if(ext2repairorphans(image, &info) < 0){
    fprintf(2, "ext2orphfix: repair failed\n");
    exit(1);
  }
  if(info.reattached_dirs > 0){
    if(ext2repairtree(image, &posttree) < 0){
      fprintf(2, "ext2orphfix: post-orphan tree repair failed\n");
      exit(1);
    }
  } else {
    memset(&posttree, 0, sizeof(posttree));
  }

  printf("ext2orphfix: image=%s dirs=%d dirents=%d reachable=%d unreachable_files=%d unreachable_dirs=%d unreachable_other=%d salvaged_bad_files=%d salvaged_bad_other=%d reclaimed_files=%d reclaimed_other=%d reclaimed_bytes=%d reclaimed_sectors=%d unique_data_blocks=%d unique_tree_blocks=%d skipped_dup=%d skipped_invalid=%d skipped_free_bitmap=%d reattached_dirs=%d created_lostfound=%d repaired_root_dot=%d repaired_root_dotdot=%d added_root_dot=%d added_root_dotdot=%d skipped_dirs=%d skipped_other=%d scan_errors=%d sync_flushed=%d clean=%s errors=%s\n",
         image,
         info.dirs_scanned,
         info.dirents_scanned,
         info.reachable_inodes,
         info.unreachable_files_found,
         info.unreachable_dirs_found,
         info.unreachable_other_found,
         info.salvaged_bad_files,
         info.salvaged_bad_other,
         info.reclaimed_files,
         info.reclaimed_other,
         info.reclaimed_bytes,
         info.reclaimed_sectors,
         info.reclaimed_unique_data_blocks,
         info.reclaimed_unique_tree_blocks,
         info.skipped_duplicate_block_refs,
         info.skipped_invalid_block_refs,
         info.skipped_free_bitmap_block_refs,
         info.reattached_dirs,
         info.created_lostfound,
         info.repaired_root_dot,
         info.repaired_root_dotdot,
         info.added_root_dot,
         info.added_root_dotdot,
         info.skipped_dirs,
         info.skipped_other,
         info.scan_errors,
         info.sync_flushed,
         yesno(info.clean_after),
         yesno(info.had_errors_after));
  if(info.reattached_dirs > 0){
    printf("ext2orphfix: post_orphan_tree dirs=%d dirents=%d repaired_filetypes=%d repaired_dot=%d repaired_dotdot=%d added_dot=%d added_dotdot=%d repaired_nlinks=%d skipped_unknown=%d revisit_skips=%d scan_errors=%d sync_flushed=%d clean=%s errors=%s\n",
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
