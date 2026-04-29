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
  char *path;
  struct ext2detachinfo info;

  if(argc == 2)
    path = argv[1];
  else if(argc == 3){
    image = argv[1];
    path = argv[2];
  } else {
    fprintf(2, "usage: ext2detachbad [image] path\n");
    exit(1);
  }

  if(ext2detach(image, path, &info) < 0){
    fprintf(2, "ext2detachbad: detach failed\n");
    exit(1);
  }

  printf("ext2detachbad: image=%s path=%s inum=%d old_nlink=%d new_nlink=%d file_type=%d detached=%s became_orphan=%s sync_flushed=%d clean=%s errors=%s\n",
         image, path, info.inum, info.old_nlink, info.new_nlink,
         info.file_type, yesno(info.detached), yesno(info.became_orphan),
         info.sync_flushed, yesno(info.clean_after), yesno(info.had_errors_after));
  exit(0);
}
