#include "kernel/types.h"
#include "kernel/param.h"
#include "user/user.h"

int
main(int argc, char *argv[])
{
  int i;
  char *nargv[MAXARG];

  if(argc < 3){
    fprintf(2, "usage: trace mask command [args ...]\n");
    exit(1);
  }

  if(trace(atoi(argv[1])) < 0){
    fprintf(2, "trace: set mask failed\n");
    exit(1);
  }

  for(i = 2; i < argc && i - 2 < MAXARG - 1; i++)
    nargv[i - 2] = argv[i];
  nargv[i - 2] = 0;

  exec(nargv[0], nargv);
  fprintf(2, "trace: exec %s failed\n", nargv[0]);
  exit(1);
}
