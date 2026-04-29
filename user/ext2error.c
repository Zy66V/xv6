#include "kernel/types.h"
#include "user/user.h"

int
main(int argc, char *argv[])
{
  char *image = "/ext2.img";
  int clear;

  if(argc < 2 || argc > 3){
    fprintf(2, "usage: ext2error set|clear [image]\n");
    exit(1);
  }
  if(strcmp(argv[1], "set") == 0)
    clear = 0;
  else if(strcmp(argv[1], "clear") == 0)
    clear = 1;
  else {
    fprintf(2, "usage: ext2error set|clear [image]\n");
    exit(1);
  }
  if(argc == 3)
    image = argv[2];

  if(ext2seterror(image, clear) < 0){
    fprintf(2, "ext2error: update failed\n");
    exit(1);
  }

  printf("ext2error: image=%s state=%s\n", image, clear ? "cleared" : "set");
  exit(0);
}
