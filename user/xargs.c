#include "kernel/types.h"
#include "kernel/param.h"
#include "user/user.h"

static int
build_args(char *line, char *exec_argv[], int base_argc)
{
  int argc;
  char *p;

  argc = base_argc;
  p = line;
  while(*p != '\0'){
    while(*p == ' ' || *p == '\t')
      p++;
    if(*p == '\0')
      break;

    if(argc >= MAXARG - 1){
      fprintf(2, "xargs: too many arguments\n");
      return -1;
    }

    exec_argv[argc++] = p;
    while(*p != '\0' && *p != ' ' && *p != '\t')
      p++;
    if(*p == '\0')
      break;
    *p++ = '\0';
  }

  exec_argv[argc] = 0;
  return argc;
}

int
main(int argc, char *argv[])
{
  char buf[512];
  char *exec_argv[MAXARG];
  int base_argc;
  int n;
  int i;
  int len;
  char ch;

  if(argc < 2){
    fprintf(2, "usage: xargs command [args ...]\n");
    exit(1);
  }

  for(i = 1; i < argc; i++)
    exec_argv[i - 1] = argv[i];
  base_argc = argc - 1;

  len = 0;
  while((n = read(0, &ch, 1)) == 1){
    if(ch == '\n'){
      if(len == 0)
        continue;

      buf[len] = '\0';
      if(build_args(buf, exec_argv, base_argc) < 0)
        exit(1);

      if(fork() == 0){
        exec(exec_argv[0], exec_argv);
        fprintf(2, "xargs: exec %s failed\n", exec_argv[0]);
        exit(1);
      }

      wait(0);
      len = 0;
      continue;
    }

    if(len + 1 >= sizeof(buf)){
      fprintf(2, "xargs: input line too long\n");
      exit(1);
    }

    buf[len++] = ch;
  }

  if(n < 0){
    fprintf(2, "xargs: read failed\n");
    exit(1);
  }

  if(len > 0){
    buf[len] = '\0';
    if(build_args(buf, exec_argv, base_argc) < 0)
      exit(1);

    if(fork() == 0){
      exec(exec_argv[0], exec_argv);
      fprintf(2, "xargs: exec %s failed\n", exec_argv[0]);
      exit(1);
    }

    wait(0);
  }

  exit(0);
}
