#include "kernel/types.h"
#include "user/user.h"

int
main(int argc, char *argv[])
{
  char *image, *path, *data;
  int off, n;

  if(argc == 4){
    image = "/ext2.img";
    path = argv[1];
    off = atoi(argv[2]);
    data = argv[3];
  } else if(argc == 5){
    image = argv[1];
    path = argv[2];
    off = atoi(argv[3]);
    data = argv[4];
  } else {
    fprintf(2, "usage: write_ext2 [image] path offset data\n");
    exit(1);
  }

  n = ext2write(image, path, data, off, strlen(data));
  if(n < 0){
    fprintf(2, "write_ext2: write failed\n");
    exit(1);
  }

  printf("write_ext2: wrote %d bytes\n", n);
  exit(0);
}
