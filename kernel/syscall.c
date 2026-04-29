#include "types.h"
#include "param.h"
#include "memlayout.h"
#include "riscv.h"
#include "spinlock.h"
#include "proc.h"
#include "syscall.h"
#include "defs.h"

// Fetch the uint64 at addr from the current process.
int
fetchaddr(uint64 addr, uint64 *ip)
{
  struct proc *p = myproc();
  if(addr >= p->sz || addr+sizeof(uint64) > p->sz) // both tests needed, in case of overflow
    return -1;
  if(copyin(p->pagetable, (char *)ip, addr, sizeof(*ip)) != 0)
    return -1;
  return 0;
}

// Fetch the nul-terminated string at addr from the current process.
// Returns length of string, not including nul, or -1 for error.
int
fetchstr(uint64 addr, char *buf, int max)
{
  struct proc *p = myproc();
  if(copyinstr(p->pagetable, buf, addr, max) < 0)
    return -1;
  return strlen(buf);
}

static uint64
argraw(int n)
{
  struct proc *p = myproc();
  switch (n) {
  case 0:
    return p->trapframe->a0;
  case 1:
    return p->trapframe->a1;
  case 2:
    return p->trapframe->a2;
  case 3:
    return p->trapframe->a3;
  case 4:
    return p->trapframe->a4;
  case 5:
    return p->trapframe->a5;
  }
  panic("argraw");
  return -1;
}

// Fetch the nth 32-bit system call argument.
void
argint(int n, int *ip)
{
  *ip = argraw(n);
}

// Retrieve an argument as a pointer.
// Doesn't check for legality, since
// copyin/copyout will do that.
void
argaddr(int n, uint64 *ip)
{
  *ip = argraw(n);
}

// Fetch the nth word-sized system call argument as a null-terminated string.
// Copies into buf, at most max.
// Returns string length if OK (including nul), -1 if error.
int
argstr(int n, char *buf, int max)
{
  uint64 addr;
  argaddr(n, &addr);
  return fetchstr(addr, buf, max);
}

// Prototypes for the functions that handle system calls.
extern uint64 sys_fork(void);
extern uint64 sys_exit(void);
extern uint64 sys_wait(void);
extern uint64 sys_pipe(void);
extern uint64 sys_read(void);
extern uint64 sys_kill(void);
extern uint64 sys_exec(void);
extern uint64 sys_fstat(void);
extern uint64 sys_chdir(void);
extern uint64 sys_dup(void);
extern uint64 sys_getpid(void);
extern uint64 sys_sbrk(void);
extern uint64 sys_sleep(void);
extern uint64 sys_uptime(void);
extern uint64 sys_open(void);
extern uint64 sys_write(void);
extern uint64 sys_mknod(void);
extern uint64 sys_unlink(void);
extern uint64 sys_link(void);
extern uint64 sys_mkdir(void);
extern uint64 sys_close(void);
extern uint64 sys_trace(void);
extern uint64 sys_sigalarm(void);
extern uint64 sys_sigreturn(void);
extern uint64 sys_bind(void);
extern uint64 sys_unbind(void);
extern uint64 sys_send(void);
extern uint64 sys_recv(void);
extern uint64 sys_ext2stat(void);
extern uint64 sys_ext2readdir(void);
extern uint64 sys_ext2read(void);
extern uint64 sys_ext2write(void);
extern uint64 sys_ext2sync(void);
extern uint64 sys_ext2cacheinfo(void);
extern uint64 sys_ext2readdirat(void);
extern uint64 sys_ext2sbinfo(void);
extern uint64 sys_ext2scanmeta(void);
extern uint64 sys_ext2scanblocks(void);
extern uint64 sys_ext2allocinodes(void);
extern uint64 sys_ext2istat(void);
extern uint64 sys_ext2repairmeta(void);
extern uint64 sys_ext2seterror(void);
extern uint64 sys_ext2repairtree(void);
extern uint64 sys_ext2repairorphans(void);
extern uint64 sys_ext2repairblocks(void);
extern uint64 sys_ext2detach(void);
#ifdef LAB_PGTBL
extern uint64 sys_pgpte(void);
extern uint64 sys_kpgtbl(void);
#endif

// An array mapping syscall numbers from syscall.h
// to the function that handles the system call.
static uint64 (*syscalls[])(void) = {
[SYS_fork]    sys_fork,
[SYS_exit]    sys_exit,
[SYS_wait]    sys_wait,
[SYS_pipe]    sys_pipe,
[SYS_read]    sys_read,
[SYS_kill]    sys_kill,
[SYS_exec]    sys_exec,
[SYS_fstat]   sys_fstat,
[SYS_chdir]   sys_chdir,
[SYS_dup]     sys_dup,
[SYS_getpid]  sys_getpid,
[SYS_sbrk]    sys_sbrk,
[SYS_sleep]   sys_sleep,
[SYS_uptime]  sys_uptime,
[SYS_open]    sys_open,
[SYS_write]   sys_write,
[SYS_mknod]   sys_mknod,
[SYS_unlink]  sys_unlink,
[SYS_link]    sys_link,
[SYS_mkdir]   sys_mkdir,
[SYS_close]   sys_close,
[SYS_trace]   sys_trace,
[SYS_sigalarm] sys_sigalarm,
[SYS_sigreturn] sys_sigreturn,
[SYS_ext2stat] sys_ext2stat,
[SYS_ext2readdir] sys_ext2readdir,
[SYS_ext2read] sys_ext2read,
[SYS_ext2write] sys_ext2write,
[SYS_ext2sync] sys_ext2sync,
[SYS_ext2cacheinfo] sys_ext2cacheinfo,
[SYS_ext2readdirat] sys_ext2readdirat,
[SYS_ext2sbinfo] sys_ext2sbinfo,
[SYS_ext2scanmeta] sys_ext2scanmeta,
[SYS_ext2scanblocks] sys_ext2scanblocks,
[SYS_ext2allocinodes] sys_ext2allocinodes,
[SYS_ext2istat] sys_ext2istat,
[SYS_ext2repairmeta] sys_ext2repairmeta,
[SYS_ext2seterror] sys_ext2seterror,
[SYS_ext2repairtree] sys_ext2repairtree,
[SYS_ext2repairorphans] sys_ext2repairorphans,
[SYS_ext2repairblocks] sys_ext2repairblocks,
[SYS_ext2detach] sys_ext2detach,
#ifdef LAB_NET
[SYS_bind]    sys_bind,
[SYS_unbind]  sys_unbind,
[SYS_send]    sys_send,
[SYS_recv]    sys_recv,
#endif
#ifdef LAB_PGTBL
[SYS_pgpte]   sys_pgpte,
[SYS_kpgtbl]  sys_kpgtbl,
#endif
};

// syscall 号到名称的映射，供 trace 和后续系统调用扩展模板复用。
static char *syscallnames[] = {
[SYS_fork]    "fork",
[SYS_exit]    "exit",
[SYS_wait]    "wait",
[SYS_pipe]    "pipe",
[SYS_read]    "read",
[SYS_kill]    "kill",
[SYS_exec]    "exec",
[SYS_fstat]   "fstat",
[SYS_chdir]   "chdir",
[SYS_dup]     "dup",
[SYS_getpid]  "getpid",
[SYS_sbrk]    "sbrk",
[SYS_sleep]   "sleep",
[SYS_uptime]  "uptime",
[SYS_open]    "open",
[SYS_write]   "write",
[SYS_mknod]   "mknod",
[SYS_unlink]  "unlink",
[SYS_link]    "link",
[SYS_mkdir]   "mkdir",
[SYS_close]   "close",
[SYS_trace]   "trace",
[SYS_sigalarm] "sigalarm",
[SYS_sigreturn] "sigreturn",
[SYS_ext2stat] "ext2stat",
[SYS_ext2readdir] "ext2readdir",
[SYS_ext2read] "ext2read",
[SYS_ext2write] "ext2write",
[SYS_ext2sync] "ext2sync",
[SYS_ext2cacheinfo] "ext2cacheinfo",
[SYS_ext2readdirat] "ext2readdirat",
[SYS_ext2sbinfo] "ext2sbinfo",
[SYS_ext2scanmeta] "ext2scanmeta",
[SYS_ext2scanblocks] "ext2scanblocks",
[SYS_ext2allocinodes] "ext2allocinodes",
[SYS_ext2istat] "ext2istat",
[SYS_ext2repairmeta] "ext2repairmeta",
[SYS_ext2seterror] "ext2seterror",
[SYS_ext2repairtree] "ext2repairtree",
[SYS_ext2repairorphans] "ext2repairorphans",
[SYS_ext2repairblocks] "ext2repairblocks",
[SYS_ext2detach] "ext2detach",
[SYS_bind]    "bind",
[SYS_unbind]  "unbind",
[SYS_send]    "send",
[SYS_recv]    "recv",
};

char*
syscallname(int num)
{
  if(num > 0 && num < NELEM(syscallnames) && syscallnames[num] != 0)
    return syscallnames[num];
  return "unknown";
}

void
syscall(void)
{
  int num;
  struct proc *p = myproc();

  num = p->trapframe->a7;
  if(num > 0 && num < NELEM(syscalls) && syscalls[num]) {
    // Use num to lookup the system call function for num, call it,
    // and store its return value in p->trapframe->a0
    p->trapframe->a0 = syscalls[num]();
    if((p->tracemask & (1 << num)) != 0){
      printf("%d: syscall %s -> %ld\n",
             p->pid, syscallname(num), p->trapframe->a0);
    }
  } else {
    printf("%d %s: unknown sys call %d\n",
            p->pid, p->name, num);
    p->trapframe->a0 = -1;
  }
}
