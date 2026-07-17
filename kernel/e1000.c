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

#define RX_RING_SIZE 16
static struct rx_desc rx_ring[RX_RING_SIZE] __attribute__((aligned(16)));

// remember where the e1000's registers live.
static volatile uint32 *regs;

struct spinlock e1000_lock;

static struct spinlock tx_lock;
static struct spinlock rx_lock;

static char *tx_bufs[TX_RING_SIZE];
static char *rx_bufs[RX_RING_SIZE];

// called by pci_init().
// xregs is the memory address at which the
// e1000's registers are mapped.
// this code loosely follows the initialization directions
// in Chapter 14 of Intel's Software Developer's Manual.
void
e1000_init(uint32 *xregs)
{
  initlock(&tx_lock, "e1000_tx");
  initlock(&rx_lock, "e1000_rx");

  memset(tx_bufs, 0, sizeof(tx_bufs));
  memset(rx_bufs, 0, sizeof(rx_bufs));

  int i;

  initlock(&e1000_lock, "e1000");

  regs = xregs;

  // Reset the device
  regs[E1000_IMS] = 0; // disable interrupts
  regs[E1000_CTL] |= E1000_CTL_RST;
  regs[E1000_IMS] = 0; // redisable interrupts
  __sync_synchronize();

  // [E1000 14.5] Transmit initialization
  memset(tx_ring, 0, sizeof(tx_ring));
  for (i = 0; i < TX_RING_SIZE; i++) {
    tx_ring[i].status = E1000_TXD_STAT_DD;
    tx_ring[i].addr = 0;
  }
  regs[E1000_TDBAL] = (uint64) tx_ring;
  if(sizeof(tx_ring) % 128 != 0)
    panic("e1000");
  regs[E1000_TDLEN] = sizeof(tx_ring);
  regs[E1000_TDH] = regs[E1000_TDT] = 0;
  
  // [E1000 14.4] Receive initialization
  memset(rx_ring, 0, sizeof(rx_ring));
  for(int i = 0; i < RX_RING_SIZE; i++){
    rx_bufs[i] = kalloc();
    if(rx_bufs[i] == 0)
      panic("e1000 rx kalloc");

    rx_ring[i].addr = (uint64)rx_bufs[i];
    rx_ring[i].status = 0;
  }
  regs[E1000_RDBAL] = (uint64) rx_ring;
  if(sizeof(rx_ring) % 128 != 0)
    panic("e1000");
  regs[E1000_RDH] = 0;
  regs[E1000_RDT] = RX_RING_SIZE - 1;
  regs[E1000_RDLEN] = sizeof(rx_ring);

  // filter by qemu's MAC address, 52:54:00:12:34:56
  regs[E1000_RA] = 0x12005452;
  regs[E1000_RA+1] = 0x5634 | (1<<31);
  // multicast table
  for (int i = 0; i < 4096/32; i++)
    regs[E1000_MTA + i] = 0;

  // transmitter control bits.
  regs[E1000_TCTL] = E1000_TCTL_EN |  // enable
    E1000_TCTL_PSP |                  // pad short packets
    (0x10 << E1000_TCTL_CT_SHIFT) |   // collision stuff
    (0x40 << E1000_TCTL_COLD_SHIFT);
  regs[E1000_TIPG] = 10 | (8<<10) | (6<<20); // inter-pkt gap

  // receiver control bits.
  regs[E1000_RCTL] = E1000_RCTL_EN | // enable receiver
    E1000_RCTL_BAM |                 // enable broadcast
    E1000_RCTL_SZ_2048 |             // 2048-byte rx buffers
    E1000_RCTL_SECRC;                // strip CRC
  
  // ask e1000 for receive interrupts.
  regs[E1000_RDTR] = 0; // interrupt after every received packet (no timer)
  regs[E1000_RADV] = 0; // interrupt after every packet (no timer)
  regs[E1000_IMS] = (1 << 7); // RXDW -- Receiver Descriptor Write Back
}

int
e1000_transmit(char *buf, int len)
{
  uint32 idx;
  struct tx_desc *desc;

  acquire(&tx_lock);

  /*
   * TDT 指向驱动下一次应该填写的描述符。
   */
  idx = regs[E1000_TDT];
  desc = &tx_ring[idx];

  /*
   * DD 没有设置，表示网卡仍在使用这个描述符。
   * 发送失败时，buf 仍归调用者所有。
   */
  if((desc->status & E1000_TXD_STAT_DD) == 0){
    release(&tx_lock);
    return -1;
  }

  /*
   * 这个描述符上一次发送的 buffer 已经使用完毕，
   * 现在才能释放。
   */
  if(tx_bufs[idx] != 0){
    kfree(tx_bufs[idx]);
    tx_bufs[idx] = 0;
  }

  /*
   * 保存新的 buffer，等该描述符下次被复用时释放。
   */
  tx_bufs[idx] = buf;

  desc->addr = (uint64)buf;
  desc->length = len;
  desc->cso = 0;
  desc->cmd = E1000_TXD_CMD_EOP | E1000_TXD_CMD_RS;
  desc->status = 0;
  desc->css = 0;
  desc->special = 0;

  /*
   * 确保描述符先写入内存，再通知设备。
   */
  __sync_synchronize();

  regs[E1000_TDT] = (idx + 1) % TX_RING_SIZE;

  release(&tx_lock);
  return 0;
}

static void
e1000_recv(void)
{
  for(;;){
    uint32 idx;
    struct rx_desc *desc;
    char *buf;
    char *newbuf;
    int len;

    acquire(&rx_lock);

    /*
     * RDT 指向最后一个已经归还给硬件的描述符，
     * 因此下一个可能完成的描述符是 RDT + 1。
     */
    idx = (regs[E1000_RDT] + 1) % RX_RING_SIZE;
    desc = &rx_ring[idx];

    if((desc->status & E1000_RXD_STAT_DD) == 0){
      release(&rx_lock);
      break;
    }

    buf = rx_bufs[idx];
    len = desc->length;

    /*
     * 旧 buffer 即将交给网络栈，必须先准备新 buffer。
     */
    newbuf = kalloc();
    if(newbuf == 0){
      /*
       * 不推进 RDT，保留当前数据包。
       * 实验正常运行时一般不会到这里。
       */
      release(&rx_lock);
      break;
    }

    rx_bufs[idx] = newbuf;
    desc->addr = (uint64)newbuf;
    desc->length = 0;
    desc->status = 0;

    __sync_synchronize();

    /*
     * 将这个描述符重新归还给 E1000。
     */
    regs[E1000_RDT] = idx;

    release(&rx_lock);

    /*
     * 不持有 rx_lock 调用 net_rx。
     * net_rx 处理 ARP 时可能调用 e1000_transmit。
     */
    net_rx(buf, len);
  }
}

void
e1000_intr(void)
{
  // tell the e1000 we've seen this interrupt;
  // without this the e1000 won't raise any
  // further interrupts.
  regs[E1000_ICR] = 0xffffffff;

  e1000_recv();
}
