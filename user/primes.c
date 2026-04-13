#include "kernel/types.h"
#include "user/user.h"

static void
run_stage(int input_fd);

static void
sieve_child(int input_fd)
{
  run_stage(input_fd);
  exit(0);
}

static void
run_stage(int input_fd)
{
  int prime;
  int value;
  int next_pipe[2];

  if(read(input_fd, &prime, sizeof(prime)) != sizeof(prime)){
    close(input_fd);
    exit(0);
  }

  printf("prime %d\n", prime);

  if(pipe(next_pipe) < 0){
    fprintf(2, "primes: pipe failed\n");
    close(input_fd);
    exit(1);
  }

  if(fork() == 0){
    close(next_pipe[1]);
    close(input_fd);
    sieve_child(next_pipe[0]);
  }

  close(next_pipe[0]);
  while(read(input_fd, &value, sizeof(value)) == sizeof(value)){
    if(value % prime != 0){
      if(write(next_pipe[1], &value, sizeof(value)) != sizeof(value)){
        fprintf(2, "primes: write failed\n");
        close(input_fd);
        close(next_pipe[1]);
        wait(0);
        exit(1);
      }
    }
  }

  close(input_fd);
  close(next_pipe[1]);
  wait(0);
}

int
main(int argc, char *argv[])
{
  int source_pipe[2];
  int value;

  if(argc != 1){
    fprintf(2, "usage: primes\n");
    exit(1);
  }

  if(pipe(source_pipe) < 0){
    fprintf(2, "primes: pipe failed\n");
    exit(1);
  }

  if(fork() == 0){
    close(source_pipe[1]);
    sieve_child(source_pipe[0]);
  }

  close(source_pipe[0]);
  for(value = 2; value <= 280; value++){
    if(write(source_pipe[1], &value, sizeof(value)) != sizeof(value)){
      fprintf(2, "primes: write failed\n");
      close(source_pipe[1]);
      wait(0);
      exit(1);
    }
  }

  close(source_pipe[1]);
  wait(0);
  exit(0);
}
