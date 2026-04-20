#include "kernel/types.h"
#include "kernel/ext2fs.h"
#include "user/user.h"

static char *
joinpath(char *buf, int bufsz, const char *dir, const char *name)
{
  int dirlen, namelen;

  dirlen = strlen(dir);
  namelen = strlen(name);
  if(strcmp(dir, "/") == 0){
    if(1 + namelen + 1 > bufsz)
      return 0;
    buf[0] = '/';
    memmove(buf + 1, name, namelen);
    buf[1 + namelen] = 0;
  } else {
    if(dirlen + 1 + namelen + 1 > bufsz)
      return 0;
    memmove(buf, dir, dirlen);
    buf[dirlen] = '/';
    memmove(buf + dirlen + 1, name, namelen);
    buf[dirlen + 1 + namelen] = 0;
  }

  if(buf[0] == 0)
    return 0;
  return buf;
}

static char
typechar(struct ext2stat *st)
{
  if((st->mode & 0xF000) == 0x4000)
    return 'd';
  if((st->mode & 0xF000) == 0x8000)
    return 'f';
  return '?';
}

static void
ls_ext2(char *image, char *path)
{
  struct ext2dirent ents[12];
  struct ext2stat st;
  char full[256];
  int n;

  n = ext2readdir(image, path, ents, 12);
  if(n < 0){
    fprintf(2, "ls_ext2: cannot read dir %s from %s\n", path, image);
    return;
  }

  for(int i = 0; i < n; i++){
    if(joinpath(full, sizeof(full), path, ents[i].name) == 0){
      fprintf(2, "ls_ext2: path too long: %s/%s\n", path, ents[i].name);
      continue;
    }
    if(ext2stat(image, full, &st) < 0){
      fprintf(2, "ls_ext2: cannot stat %s\n", full);
      continue;
    }
    printf("%s %d %d %d\n", ents[i].name, typechar(&st), st.inum, st.size);
  }
}

int
main(int argc, char *argv[])
{
  char *image = "/ext2.img";
  char *path = "/";

  if(argc == 2)
    path = argv[1];
  else if(argc == 3){
    image = argv[1];
    path = argv[2];
  } else if(argc > 3){
    fprintf(2, "usage: ls_ext2 [image] [path]\n");
    exit(1);
  }

  ls_ext2(image, path);
  exit(0);
}
