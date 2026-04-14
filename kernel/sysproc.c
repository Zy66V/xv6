#include "types.h"
#include "riscv.h"
#include "debug.h"
#include "defs.h"
#include "param.h"
#include "memlayout.h"
#include "spinlock.h"
#include "proc.h"

#ifdef LAB_PGTBL
extern pagetable_t kernel_pagetable;
#endif

uint64
sys_exit(void)
{
  int n;
  argint(0, &n);
  exit(n);
  return 0;  // not reached
}

uint64
sys_getpid(void)
{
  return myproc()->pid;
}

uint64
sys_fork(void)
{
  return fork();
}

uint64
sys_wait(void)
{
  uint64 p;
  argaddr(0, &p);
  return wait(p);
}

uint64
sys_sbrk(void)
{
  uint64 addr;
  int n;

  argint(0, &n);
  // sbrk() 按 Unix 约定返回扩展前的旧堆顶地址。
  addr = myproc()->sz;
  if(growproc(n) < 0)
    return -1;
  return addr;
}

uint64
sys_sleep(void)
{
  int n;
  uint ticks0;

#ifdef LAB_TRAPS
  backtrace();
#endif
  argint(0, &n);
  if(n < 0)
    n = 0;
  acquire(&tickslock);
  ticks0 = ticks;
  while(ticks - ticks0 < n){
    if(killed(myproc())){
      release(&tickslock);
      return -1;
    }
    sleep(&ticks, &tickslock);
  }
  release(&tickslock);
  return 0;
}

uint64
sys_kill(void)
{
  int pid;

  argint(0, &pid);
  return kill(pid);
}

// return how many clock tick interrupts have occurred
// since start.
uint64
sys_uptime(void)
{
  uint xticks;

  acquire(&tickslock);
  xticks = ticks;
  release(&tickslock);
  return xticks;
}

// 注册或关闭用户态周期 handler。
// interval=0 表示关闭；关闭不会立刻清除 alarm_active，
// 避免 handler 尚未 sigreturn() 前出现重入窗口。
uint64
sys_sigalarm(void)
{
  int interval;
  uint64 handler;
  struct proc *p = myproc();

  argint(0, &interval);
  argaddr(1, &handler);
  p->alarm_interval = interval;
  p->alarm_handler = interval > 0 ? handler : 0;
  p->alarm_ticks = 0;
  KDBG(DBG_TRAP, "sigalarm: pid=%d interval=%d handler=0x%lx\n",
       p->pid, p->alarm_interval, p->alarm_handler);
  return 0;
}

// 从用户 alarm handler 返回到被打断的位置。
// 返回被打断上下文中的 a0，保证用户寄存器语义保持一致。
uint64
sys_sigreturn(void)
{
  struct proc *p = myproc();

  memmove(p->trapframe, &p->alarm_tf, sizeof(p->alarm_tf));
  p->alarm_active = 0;
  KDBG(DBG_TRAP, "sigreturn: pid=%d resume_epc=0x%lx\n",
       p->pid, p->trapframe->epc);
  return p->trapframe->a0;
}

#ifdef LAB_PGTBL
uint64
sys_pgpte(void)
{
  uint64 va;
  struct proc *p;
  pte_t *pte;

  p = myproc();
  argaddr(0, &va);
  pte = pgpte(p->pagetable, va);
  if(pte != 0)
    return (uint64)*pte;
  return 0;
}

uint64
sys_kpgtbl(void)
{
  vmprint(kernel_pagetable);
  return 0;
}
#endif

uint64
sys_trace(void)
{
  int mask;

  argint(0, &mask);
  myproc()->tracemask = mask;
  return 0;
}
