#include "types.h"
#include "param.h"
#include "memlayout.h"
#include "riscv.h"
#include "spinlock.h"
#include "proc.h"
#include "defs.h"
#include "e1000_dev.h"

#define TX_RING_SIZE 16
static struct tx_desc tx_ring[TX_RING_SIZE] __attribute__((aligned(16)));
static char *tx_bufs[TX_RING_SIZE];

#define RX_RING_SIZE 16
static struct rx_desc rx_ring[RX_RING_SIZE] __attribute__((aligned(16)));
static char *rx_bufs[RX_RING_SIZE];

static volatile uint32 *regs;

struct spinlock e1000_lock;

void
e1000_init(uint32 *xregs)
{
  int i;

  initlock(&e1000_lock, "e1000");
  regs = xregs;

  regs[E1000_IMS] = 0;
  regs[E1000_CTL] |= E1000_CTL_RST;
  regs[E1000_IMS] = 0;
  __sync_synchronize();

  memset(tx_ring, 0, sizeof(tx_ring));
  for(i = 0; i < TX_RING_SIZE; i++) {
    tx_ring[i].status = E1000_TXD_STAT_DD;
    tx_bufs[i] = 0;
  }
  regs[E1000_TDBAL] = (uint64)tx_ring;
  if(sizeof(tx_ring) % 128 != 0)
    panic("e1000");
  regs[E1000_TDLEN] = sizeof(tx_ring);
  regs[E1000_TDH] = regs[E1000_TDT] = 0;

  memset(rx_ring, 0, sizeof(rx_ring));
  for(i = 0; i < RX_RING_SIZE; i++) {
    rx_bufs[i] = kalloc();
    if(rx_bufs[i] == 0)
      panic("e1000");
    rx_ring[i].addr = (uint64)rx_bufs[i];
  }
  regs[E1000_RDBAL] = (uint64)rx_ring;
  if(sizeof(rx_ring) % 128 != 0)
    panic("e1000");
  regs[E1000_RDH] = 0;
  regs[E1000_RDT] = RX_RING_SIZE - 1;
  regs[E1000_RDLEN] = sizeof(rx_ring);

  regs[E1000_RA] = 0x12005452;
  regs[E1000_RA+1] = 0x5634 | (1<<31);
  for(int j = 0; j < 4096/32; j++)
    regs[E1000_MTA + j] = 0;

  regs[E1000_TCTL] = E1000_TCTL_EN |
    E1000_TCTL_PSP |
    (0x10 << E1000_TCTL_CT_SHIFT) |
    (0x40 << E1000_TCTL_COLD_SHIFT);
  regs[E1000_TIPG] = 10 | (8<<10) | (6<<20);

  regs[E1000_RCTL] = E1000_RCTL_EN |
    E1000_RCTL_BAM |
    E1000_RCTL_SZ_2048 |
    E1000_RCTL_SECRC;

  regs[E1000_RDTR] = 0;
  regs[E1000_RADV] = 0;
  regs[E1000_IMS] = (1 << 7);
}

int
e1000_transmit(char *buf, int len)
{
  acquire(&e1000_lock);

  uint32 idx = regs[E1000_TDT];
  if((tx_ring[idx].status & E1000_TXD_STAT_DD) == 0){
    release(&e1000_lock);
    return -1;
  }

  if(tx_bufs[idx] != 0)
    kfree(tx_bufs[idx]);
  tx_bufs[idx] = buf;

  tx_ring[idx].addr = (uint64)buf;
  tx_ring[idx].length = len;
  tx_ring[idx].cmd = E1000_TXD_CMD_RS | E1000_TXD_CMD_EOP;
  tx_ring[idx].status = 0;

  regs[E1000_TDT] = (idx + 1) % TX_RING_SIZE;
  release(&e1000_lock);
  return 0;
}

static void
e1000_recv(void)
{
  acquire(&e1000_lock);
  for(;;){
    uint32 idx = (regs[E1000_RDT] + 1) % RX_RING_SIZE;
    if((rx_ring[idx].status & E1000_RXD_STAT_DD) == 0){
      release(&e1000_lock);
      return;
    }

    char *buf = rx_bufs[idx];
    int len = rx_ring[idx].length;
    char *newbuf = kalloc();
    if(newbuf == 0)
      panic("e1000_recv");

    rx_bufs[idx] = newbuf;
    rx_ring[idx].addr = (uint64)newbuf;
    rx_ring[idx].status = 0;
    regs[E1000_RDT] = idx;

    release(&e1000_lock);
    net_rx(buf, len);
    acquire(&e1000_lock);
  }
}

void
e1000_intr(void)
{
  regs[E1000_ICR] = 0xffffffff;
  e1000_recv();
}
