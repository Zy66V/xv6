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
  struct ext2treefixinfo info;

  if(argc == 2)
    image = argv[1];
  else if(argc > 2){
    fprintf(2, "usage: ext2repairtree [image]\n");
    exit(1);
  }

  if(ext2repairtree(image, &info) < 0){
    fprintf(2, "ext2repairtree: repair failed\n");
    exit(1);
  }

  printf("ext2repairtree: image=%s dirs=%d dirents=%d repaired_filetypes=%d repaired_dot=%d repaired_dotdot=%d added_dot=%d added_dotdot=%d repaired_nlinks=%d skipped_unknown=%d revisit_skips=%d scan_errors=%d sync_flushed=%d clean=%s errors=%s\n",
         image,
         info.dirs_scanned,
         info.dirents_scanned,
         info.repaired_dirent_file_types,
         info.repaired_dot_inums,
         info.repaired_dotdot_inums,
         info.added_dot_entries,
         info.added_dotdot_entries,
         info.repaired_nlinks,
         info.skipped_unknown_targets,
         info.revisit_skips,
         info.scan_errors,
         info.sync_flushed,
         yesno(info.clean_after),
         yesno(info.had_errors_after));
  exit(0);
}
