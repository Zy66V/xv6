#include "kernel/types.h"
#include "user/user.h"

char buf[512];

static void
cat_ext2(char *image, char *path)
{
  int n, off;

  off = 0;
  while((n = ext2read(image, path, buf, off, sizeof(buf))) > 0){
    if(write(1, buf, n) != n){
      fprintf(2, "cat_ext2: write error\n");
      exit(1);
    }
    off += n;
  }

  if(n < 0){
    fprintf(2, "cat_ext2: cannot read %s from %s\n", path, image);
    exit(1);
  }
}

int
main(int argc, char *argv[])
{
  char *image = "/ext2.img";
  char *path;

  if(argc == 2)
    path = argv[1];
  else if(argc == 3){
    image = argv[1];
    path = argv[2];
  } else {
    fprintf(2, "usage: cat_ext2 [image] path\n");
    exit(1);
  }

  cat_ext2(image, path);
  exit(0);
}
