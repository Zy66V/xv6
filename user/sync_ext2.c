#include "kernel/types.h"
#include "user/user.h"

int
main(int argc, char *argv[])
{
  char *image = "/ext2.img";
  int n;

  if(argc == 2)
    image = argv[1];
  else if(argc > 2){
    fprintf(2, "usage: sync_ext2 [image]\n");
    exit(1);
  }

  n = ext2sync(image);
  if(n < 0){
    fprintf(2, "sync_ext2: sync failed\n");
    exit(1);
  }

  printf("sync_ext2: flushed %d dirty objects\n", n);
  exit(0);
}
