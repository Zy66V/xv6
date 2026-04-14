#include "types.h"
#include "param.h"
#include "memlayout.h"
#include "riscv.h"
#include "debug.h"
#include "spinlock.h"
#include "proc.h"
#include "defs.h"

struct spinlock tickslock;
uint ticks;

extern char trampoline[], uservec[], userret[];

// in kernelvec.S, calls kerneltrap().
void kernelvec();

extern int devintr();

static int
trap_is_page_fault(uint64 scause)
{
  return scause == 12 || scause == 13 || scause == 15;
}

static char *
trap_scause_name(uint64 scause)
{
  switch(scause){
  case 2:
    return "illegal instruction";
  case 8:
    return "ecall from U-mode";
  case 12:
    return "instruction page fault";
  case 13:
    return "load page fault";
  case 15:
    return "store/amo page fault";
  case 0x8000000000000005L:
    return "supervisor timer interrupt";
  case 0x8000000000000009L:
    return "supervisor external interrupt";
  default:
    return "unknown trap";
  }
}

void
trapinit(void)
{
  initlock(&tickslock, "time");
}

// 让当前 hart 在内核态发生 trap 时跳到 kernelvec。
// 用户态 trap 的入口由 usertrapret() 动态切回 trampoline 中的 uservec。
void
trapinithart(void)
{
  w_stvec((uint64)kernelvec);
}

// 处理来自用户态的系统调用、异常或中断。
// 入口在 trampoline.S 的 uservec，那里先完成“保存用户寄存器 + 切到内核页表”。
void
usertrap(void)
{
  int which_dev = 0;
  uint64 scause = r_scause();
  uint64 stval = r_stval();

  if((r_sstatus() & SSTATUS_SPP) != 0)
    panic("usertrap: not from user mode");

  // send interrupts and exceptions to kerneltrap(),
  // since we're now in the kernel.
  w_stvec((uint64)kernelvec);

  struct proc *p = myproc();
  
  // save user program counter.
  p->trapframe->epc = r_sepc();
  
  if(scause == 8){
    // system call

    if(killed(p))
      exit(-1);

    // sepc points to the ecall instruction,
    // but we want to return to the next instruction.
    p->trapframe->epc += 4;

    // an interrupt will change sepc, scause, and sstatus,
    // so enable only now that we're done with those registers.
    intr_on();

    KDBG(DBG_TRAP, "usertrap: pid=%d syscall sepc=0x%lx\n",
         p->pid, p->trapframe->epc - 4);

    syscall();
  } else if(scause == 15){
    // COW fork 下，用户写共享页会在这里触发 store page fault。
    // 成功处理后直接继续返回用户态；失败则按非法访问杀死进程。
    if(cowalloc(p->pagetable, stval) < 0){
      KDBG(DBG_VM, "cow fault failed: pid=%d sepc=0x%lx stval=0x%lx\n",
           p->pid, r_sepc(), stval);
      setkilled(p);
    } else {
      KDBG(DBG_VM, "cow fault handled: pid=%d sepc=0x%lx stval=0x%lx\n",
           p->pid, r_sepc(), stval);
    }
  } else if((which_dev = devintr()) != 0){
    if(which_dev == 2 && p->alarm_interval > 0 && p->alarm_active == 0){
      p->alarm_ticks++;
      if(p->alarm_ticks >= p->alarm_interval){
        p->alarm_ticks = 0;
        p->alarm_active = 1;
        memmove(&p->alarm_tf, p->trapframe, sizeof(p->alarm_tf));
        p->trapframe->epc = p->alarm_handler;
        KDBG(DBG_TRAP, "sigalarm: pid=%d deliver handler=0x%lx interrupted_epc=0x%lx\n",
             p->pid, p->alarm_handler, p->alarm_tf.epc);
      }
    }
  } else {
    if(trap_is_page_fault(scause)){
      KDBG(DBG_VM, "page fault: pid=%d scause=%s sepc=0x%lx stval=0x%lx\n",
           p->pid, trap_scause_name(scause), r_sepc(), stval);
    } else {
      KDBG(DBG_TRAP, "usertrap: pid=%d scause=%s(0x%lx) sepc=0x%lx stval=0x%lx\n",
           p->pid, trap_scause_name(scause), scause, r_sepc(), stval);
    }
    printf("usertrap(): unexpected scause 0x%lx pid=%d\n", scause, p->pid);
    printf("            sepc=0x%lx stval=0x%lx\n", r_sepc(), stval);
    setkilled(p);
  }

  if(killed(p))
    exit(-1);

  // give up the CPU if this is a timer interrupt.
  if(which_dev == 2)
    yield();

  usertrapret();
}

// 把 trap 目的地切回 trampoline 的 uservec，并准备好 sret 返回用户态所需的寄存器。
void
usertrapret(void)
{
  struct proc *p = myproc();

  // we're about to switch the destination of traps from
  // kerneltrap() to usertrap(), so turn off interrupts until
  // we're back in user space, where usertrap() is correct.
  intr_off();

  // send syscalls, interrupts, and exceptions to uservec in trampoline.S
  uint64 trampoline_uservec = TRAMPOLINE + (uservec - trampoline);
  w_stvec(trampoline_uservec);

  // set up trapframe values that uservec will need when
  // the process next traps into the kernel.
  p->trapframe->kernel_satp = r_satp();         // kernel page table
  p->trapframe->kernel_sp = p->kstack + PGSIZE; // process's kernel stack
  p->trapframe->kernel_trap = (uint64)usertrap;
  p->trapframe->kernel_hartid = r_tp();         // hartid for cpuid()

  // set up the registers that trampoline.S's sret will use
  // to get to user space.
  
  // set S Previous Privilege mode to User.
  unsigned long x = r_sstatus();
  x &= ~SSTATUS_SPP; // clear SPP to 0 for user mode
  x |= SSTATUS_SPIE; // enable interrupts in user mode
  w_sstatus(x);

  // set S Exception Program Counter to the saved user pc.
  w_sepc(p->trapframe->epc);

  // tell trampoline.S the user page table to switch to.
  uint64 satp = MAKE_SATP(p->pagetable);

  // jump to userret in trampoline.S at the top of memory, which 
  // switches to the user page table, restores user registers,
  // and switches to user mode with sret.
  uint64 trampoline_userret = TRAMPOLINE + (userret - trampoline);
  ((void (*)(uint64))trampoline_userret)(satp);
}

// 内核态发生中断或异常时走这里。
// 和 usertrap() 不同，这里已经在内核页表和当前内核栈上，不需要 trampoline 切换。
void 
kerneltrap()
{
  int which_dev = 0;
  uint64 sepc = r_sepc();
  uint64 sstatus = r_sstatus();
  uint64 scause = r_scause();
  
  if((sstatus & SSTATUS_SPP) == 0)
    panic("kerneltrap: not from supervisor mode");
  if(intr_get() != 0)
    panic("kerneltrap: interrupts enabled");

  if((which_dev = devintr()) == 0){
    // interrupt or trap from an unknown source
    KDBG(DBG_TRAP, "kerneltrap: scause=%s(0x%lx) sepc=0x%lx stval=0x%lx\n",
         trap_scause_name(scause), scause, sepc, r_stval());
    printf("scause=0x%lx sepc=0x%lx stval=0x%lx\n", scause, r_sepc(), r_stval());
    panic("kerneltrap");
  }

  // give up the CPU if this is a timer interrupt.
  if(which_dev == 2 && myproc() != 0)
    yield();

  // the yield() may have caused some traps to occur,
  // so restore trap registers for use by kernelvec.S's sepc instruction.
  w_sepc(sepc);
  w_sstatus(sstatus);
}

void
clockintr()
{
  if(cpuid() == 0){
    acquire(&tickslock);
    ticks++;
    wakeup(&ticks);
    release(&tickslock);
  }

  // ask for the next timer interrupt. this also clears
  // the interrupt request. 1000000 is about a tenth
  // of a second.
  w_stimecmp(r_time() + 1000000);
}

// 识别并处理设备中断或时钟中断。
// 返回值约定：
//   2 -> timer interrupt
//   1 -> 其他已识别设备中断
//   0 -> 不是已知设备中断，交给上层当作异常处理
int
devintr()
{
  uint64 scause = r_scause();

  if(scause == 0x8000000000000009L){
    // this is a supervisor external interrupt, via PLIC.

    // irq indicates which device interrupted.
    int irq = plic_claim();

    if(irq == UART0_IRQ){
      uartintr();
    } else if(irq == VIRTIO0_IRQ){
      virtio_disk_intr();
#ifdef LAB_NET
    } else if(irq == E1000_IRQ){
      e1000_intr();
#endif
    } else if(irq){
      printf("unexpected interrupt irq=%d\n", irq);
    }

    KDBG(DBG_TRAP, "devintr: external irq=%d\n", irq);

    // the PLIC allows each device to raise at most one
    // interrupt at a time; tell the PLIC the device is
    // now allowed to interrupt again.
    if(irq)
      plic_complete(irq);

    return 1;
  } else if(scause == 0x8000000000000005L){
    // timer interrupt.
    KDBG(DBG_TRAP, "devintr: timer interrupt on hart %d\n", cpuid());
    clockintr();
    return 2;
  } else {
    return 0;
  }
}
