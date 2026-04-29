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
  struct ext2blockfixinfo info;

  if(argc == 2)
    image = argv[1];
  else if(argc > 2){
    fprintf(2, "usage: ext2blkfix [image]\n");
    exit(1);
  }

  if(ext2repairblocks(image, &info) < 0){
    fprintf(2, "ext2blkfix: repair failed\n");
    exit(1);
  }

  printf("ext2blkfix: image=%s referenced_data=%d referenced_tree=%d free_bitmap_before=%d repaired_block_bits=%d first_repaired_block=%d resynced_sb_fields=%d resynced_gd_block_fields=%d resynced_groups=%d duplicate=%d invalid=%d zero_mode_unexpected=%d repairable=%s sync_flushed=%d clean=%s errors=%s\n",
         image,
         info.referenced_data_blocks,
         info.referenced_tree_blocks,
         info.free_bitmap_refs_before,
         info.repaired_block_bits,
         info.first_repaired_block == 0xFFFFFFFF ? -1 : info.first_repaired_block,
         info.resynced_superblock_fields,
         info.resynced_group_block_fields,
         info.resynced_groups,
         info.duplicate_block_refs,
         info.invalid_block_refs,
         info.zero_mode_unexpected,
         yesno(info.repairable),
         info.sync_flushed,
         yesno(info.clean_after),
         yesno(info.had_errors_after));
  exit(0);
}
