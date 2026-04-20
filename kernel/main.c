#include "types.h"
#include "param.h"
#include "memlayout.h"
#include "riscv.h"
#include "debug.h"
#include "defs.h"

volatile static int started = 0;

// start() 在所有 hart 上通过 mret 跳转到这里。
// hart0 负责完成全局初始化，其余 hart 等待基线环境就绪后再开启本地分页和中断。
void
main()
{
  if(cpuid() == 0){
    consoleinit();
#ifdef LAB_LOCK
    statsinit();
#endif
    printfinit();
    printf("\n");
    printf("xv6 kernel is booting\n");
    printf("\n");
    kinit();         // physical page allocator
    kvminit();       // create kernel page table
    kvminithart();   // turn on paging
    procinit();      // process table
    trapinit();      // trap vectors
    trapinithart();  // install kernel trap vector
    plicinit();      // set up interrupt controller
    plicinithart();  // ask PLIC for device interrupts
    binit();         // buffer cache
    ext2init();      // readonly ext2 inode cache for graduation-project stages
    iinit();         // inode table
    fileinit();      // file table
    virtio_disk_init(); // emulated hard disk
#ifdef LAB_NET
    netinit();       // initialize software UDP port queues
    pci_init();      // initialize the e1000 NIC used by the net lab
#endif
    userinit();      // first user process
    KDBG(DBG_BOOT, "hart %d finished global init, entering scheduler\n", cpuid());
    __sync_synchronize();
    started = 1;
  } else {
    while(started == 0)
      ;
    __sync_synchronize();
    KDBG(DBG_BOOT, "hart %d starting secondary hart setup\n", cpuid());
    kvminithart();    // turn on paging
    trapinithart();   // install kernel trap vector
    plicinithart();   // ask PLIC for device interrupts
  }

  scheduler();        
}
