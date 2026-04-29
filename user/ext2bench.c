#include "kernel/types.h"
#include "kernel/ext2fs.h"
#include "user/user.h"

static char buf[256];
static char wbuf[4096];

static void
print_stats(struct ext2cacheinfo *st)
{
  printf("hits=%d misses=%d prefetches=%d prefetch_hits=%d delayed_writes=%d writebacks=%d syncs=%d dirty_blocks=%d dirty_inodes=%d\n",
         st->hits, st->misses, st->prefetches, st->prefetch_hits,
         st->delayed_writes, st->writebacks, st->syncs,
         st->dirty_blocks, st->dirty_inodes);
}

static void
print_delta(struct ext2cacheinfo *before, struct ext2cacheinfo *after)
{
  struct ext2cacheinfo d;

  d.hits = after->hits - before->hits;
  d.misses = after->misses - before->misses;
  d.prefetches = after->prefetches - before->prefetches;
  d.prefetch_hits = after->prefetch_hits - before->prefetch_hits;
  d.delayed_writes = after->delayed_writes - before->delayed_writes;
  d.writebacks = after->writebacks - before->writebacks;
  d.syncs = after->syncs - before->syncs;
  d.dirty_blocks = after->dirty_blocks;
  d.dirty_inodes = after->dirty_inodes;
  print_stats(&d);
}

static void
seqread(char *image, char *path, int loops)
{
  struct ext2stat st;
  struct ext2cacheinfo before, after;
  int total = 0, n;

  if(ext2stat(image, path, &st) < 0){
    fprintf(2, "ext2bench: cannot stat %s\n", path);
    exit(1);
  }
  ext2cacheinfo(&before);
  for(int l = 0; l < loops; l++){
    for(int off = 0; off < st.size; off += sizeof(buf)){
      n = ext2read(image, path, buf, off, sizeof(buf));
      if(n < 0){
        fprintf(2, "ext2bench: seqread failed at off=%d\n", off);
        exit(1);
      }
      total += n;
      if(n < sizeof(buf))
        break;
    }
  }
  ext2cacheinfo(&after);
  printf("seqread bytes=%d loops=%d\n", total, loops);
  print_delta(&before, &after);
}

static uint
lcg_next(uint x)
{
  return x * 1103515245 + 12345;
}

static void
randread(char *image, char *path, int count)
{
  struct ext2stat st;
  struct ext2cacheinfo before, after;
  uint seed = 1;
  int total = 0, off, n;

  if(ext2stat(image, path, &st) < 0){
    fprintf(2, "ext2bench: cannot stat %s\n", path);
    exit(1);
  }
  if(st.size == 0){
    fprintf(2, "ext2bench: empty file %s\n", path);
    exit(1);
  }

  ext2cacheinfo(&before);
  for(int i = 0; i < count; i++){
    seed = lcg_next(seed);
    off = seed % st.size;
    n = ext2read(image, path, buf, off, 64);
    if(n < 0){
      fprintf(2, "ext2bench: randread failed at off=%d\n", off);
      exit(1);
    }
    total += n;
  }
  ext2cacheinfo(&after);
  printf("randread bytes=%d ops=%d\n", total, count);
  print_delta(&before, &after);
}

static void
seqwrite(char *image, char *path, int loops, int chunksz)
{
  struct ext2cacheinfo before, after;
  int total = 0, n;

  if(chunksz <= 0 || chunksz > sizeof(wbuf)){
    fprintf(2, "ext2bench: invalid chunk size %d\n", chunksz);
    exit(1);
  }

  ext2cacheinfo(&before);
  for(int i = 0; i < loops; i++){
    memset(wbuf, 0, chunksz);
    wbuf[0] = 'S';
    wbuf[1] = '1';
    wbuf[2] = '2';
    wbuf[3] = '-';
    wbuf[4] = '0' + (i / 10) % 10;
    wbuf[5] = '0' + (i % 10);
    wbuf[6] = '\n';
    n = ext2write(image, path, wbuf, i * chunksz, chunksz);
    if(n < 0){
      fprintf(2, "ext2bench: seqwrite failed at chunk=%d\n", i);
      exit(1);
    }
    total += n;
  }
  ext2cacheinfo(&after);
  printf("seqwrite bytes=%d chunks=%d chunksz=%d\n", total, loops, chunksz);
  print_delta(&before, &after);
}

int
main(int argc, char *argv[])
{
  char *image = "/ext2.img";
  char *path = "/seq.txt";
  int arg = 1;
  int loops;
  int chunksz = 64;
  struct ext2cacheinfo st;

  if(argc < 2){
    fprintf(2, "usage: ext2bench mode [image] [path] [count] [chunk]\n");
    exit(1);
  }

  if(strcmp(argv[arg], "stats") == 0){
    if(ext2cacheinfo(&st) < 0){
      fprintf(2, "ext2bench: stats failed\n");
      exit(1);
    }
    print_stats(&st);
    exit(0);
  }

  if(argc > 2 && argv[2][0] == '/'){
    image = argv[2];
    arg++;
  }
  if(argc > arg + 1)
    path = argv[arg + 1];

  if(strcmp(argv[1], "seqread") == 0){
    loops = argc > arg + 2 ? atoi(argv[arg + 2]) : 2;
    seqread(image, path, loops);
  } else if(strcmp(argv[1], "randread") == 0){
    loops = argc > arg + 2 ? atoi(argv[arg + 2]) : 16;
    randread(image, path, loops);
  } else if(strcmp(argv[1], "seqwrite") == 0){
    loops = argc > arg + 2 ? atoi(argv[arg + 2]) : 8;
    chunksz = argc > arg + 3 ? atoi(argv[arg + 3]) : 64;
    seqwrite(image, argc > arg + 1 ? path : "/rw.txt", loops, chunksz);
  } else {
    fprintf(2, "ext2bench: unknown mode %s\n", argv[1]);
    exit(1);
  }

  exit(0);
}
