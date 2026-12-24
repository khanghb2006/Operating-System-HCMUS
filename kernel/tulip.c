//
// A driver for qemu's "tulip" DEC 21143 NIC.
//
// see: Digital Semiconductor 21143 PCI/CardBus 10/100-Mb/s Ethernet
//      LAN Controller Hardware Reference Manual
//

#include "types.h"
#include "param.h"
#include "memlayout.h"
#include "riscv.h"
#include "spinlock.h"
#include "proc.h"
#include "defs.h"

// Task 1: Ring configuration
#define TX_RING_SIZE 4
#define RX_RING_SIZE 4
#define RX_BUF_SIZE  1020

// Descriptor flags
#define DESC_OWN    (1U << 31)
#define TX_END_RING (1U << 25)
#define RX_END_RING (1U << 25)

// CSR register offsets
#define CSR(n)   ((n) * 2)
#define CSR0_SWR (1U << 0)

// CSR5 : status register
#define CSR5_TI (1U << 0)
#define CSR5_RI (1U << 6)

// CSR6: Operation Mode Register
#define CSR6_MBO (1U << 25)
#define CSR6_ST  (1U << 13)
#define CSR6_SR  (1U << 1)
#define CSR6_PR  (1U << 6)

// CSR7: Interrupt Enable Register
#define CSR7_NIE (1U << 16)
#define CSR7_RIE (1U << 6)
#define CSR7_TIE (1U << 0)

// Task 2: Transmit descriptor flags
#define TX_FIRST_SEG (1U << 29)
#define TX_LAST_SEG  (1U << 30)
#define TX_INT_COMP  (1U << 31)
#define TX_LEN_MASK  0x7FFU

// Task 3: Receive descriptor flags
#define RX_LEN_SHIFT 16
#define RX_LEN_MASK  0x3FFFU

#define RX_FIRST_SEG (1U << 9)
#define RX_LAST_SEG  (1U << 8)
#define RX_ERROR     (1U << 15)

#define ETH_CRC_SIZE    4
#define ETH_HEADER_SIZE 14

// Transmit descriptor
struct tx_desc {
  uint32 tdes0;
  uint32 tdes1;
  uint32 tdes2;
  uint32 tdes3;
};

// Receive descriptor
struct rx_desc {
  uint32 rdes0;
  uint32 rdes1;
  uint32 rdes2;
  uint32 rdes3;
};

// Descriptor rings
static struct tx_desc tx_ring[TX_RING_SIZE];
static struct rx_desc rx_ring[RX_RING_SIZE];

// Memory-mapped CSR registers
static volatile uint32 *regs;

// Transmit ring management
static int tx_next;
static char *tx_bufs[TX_RING_SIZE];
static struct spinlock tx_lock;

// Receive ring management
static int rx_next;
static struct spinlock rx_lock;

// called by pci_init().
// csrs is the memory address at which the
// tulip's 16 command and status registers (CSRs) are mapped.
//
void
tulip_init(volatile uint64 *csr0)
{
  regs = (volatile uint32 *)csr0;

  // Reset the Tulip NIC
  regs[CSR(0)] = CSR0_SWR;
  __sync_synchronize();

  for (volatile int i = 0; i < 10000; i++)
    ;

  initlock(&tx_lock, "tulip_tx");
  tx_next = 0;

  initlock(&rx_lock, "tulip_rx");
  rx_next = 0;

  memset(tx_bufs, 0, sizeof(tx_bufs));

  // Initialize transmit ring
  memset(tx_ring, 0, sizeof(tx_ring));

  tx_ring[TX_RING_SIZE - 1].tdes1 |= TX_END_RING;

  // Initialize receive ring
  memset(rx_ring, 0, sizeof(rx_ring));

  for (int i = 0; i < RX_RING_SIZE; i++) {
    char *buf = kalloc();

    if (buf == 0)
      panic("tulip_init: kalloc failed");

    rx_ring[i].rdes2 = (uint32)(uint64)buf;

    rx_ring[i].rdes1 = RX_BUF_SIZE;

    if (i == RX_RING_SIZE - 1)
      rx_ring[i].rdes1 |= RX_END_RING;

    rx_ring[i].rdes0 = DESC_OWN;
  }

  // Ensure descriptors are initialized before starting the NIC
  __sync_synchronize();

  // Set receive and transmit ring base addresses
  regs[CSR(3)] = (uint32)(uint64)rx_ring;
  regs[CSR(4)] = (uint32)(uint64)tx_ring;

  // Enable interrupts
  regs[CSR(7)] = CSR7_NIE | CSR7_RIE | CSR7_TIE;

  // Start transmit and receive processes
  regs[CSR(6)] = CSR6_MBO | CSR6_ST | CSR6_SR | CSR6_PR;

  printk("tulip_init: initialized successfully\n");
}

//
// buf contains an ethernet frame.
// tulip_xmit() should ask the tulip NIC to transmit the packet.
// the tulip driver should kfree(buf) when it's done.
//
void
tulip_xmit(char *buf, int len)
{
  // Validate the input
  if (buf == 0)
    return;

  if (len <= 0 || (uint32)len > TX_LEN_MASK) {
    kfree(buf);
    return;
  }

  acquire(&tx_lock);

  int i = tx_next;

  volatile struct tx_desc *desc = &tx_ring[i];

  // Check whether the NIC still owns this descriptor
  if (desc->tdes0 & DESC_OWN) {
    release(&tx_lock);
    kfree(buf);
    return;
  }

  __sync_synchronize();

  // Free the previous completed transmission buffer
  if (tx_bufs[i] != 0) {
    kfree(tx_bufs[i]);
    tx_bufs[i] = 0;
  }

  // Remember the new buffer
  tx_bufs[i] = buf;

  // Set the buffer address
  desc->tdes2 = (uint32)(uint64)buf;
  desc->tdes3 = 0;

  // Set packet length and segment flags
  desc->tdes1 = (uint32)len | TX_FIRST_SEG | TX_LAST_SEG | TX_INT_COMP;

  // Preserve the end-of-ring flag
  if (i == TX_RING_SIZE - 1)
    desc->tdes1 |= TX_END_RING;

  __sync_synchronize();

  // Transfer descriptor ownership to NIC
  desc->tdes0 = DESC_OWN;

  __sync_synchronize();

  // Move to the next descriptor
  tx_next = (tx_next + 1) % TX_RING_SIZE;

  // Notify NIC to poll the transmit ring
  regs[CSR(1)] = 1;

  release(&tx_lock);
}

static void tulip_rx_drain(void)
{

  acquire(&rx_lock);

  while (1) {
    int i = rx_next;

    volatile struct rx_desc *desc = &rx_ring[i];

    uint32 rx_status = desc->rdes0;

    // Stop when the NIC still owns the descriptor
    if (rx_status & DESC_OWN)
      break;

    __sync_synchronize();

    // Extract the received frame length
    int len = (rx_status >> RX_LEN_SHIFT) & RX_LEN_MASK;

    // Get the current receive buffer
    char *buf = (char *)(uint64)desc->rdes2;

    char *newbuf = 0;

    // Check that the descriptor contains a valid complete frame
    if (!(rx_status & RX_ERROR) && (rx_status & RX_FIRST_SEG) &&
        (rx_status & RX_LAST_SEG) && len >= ETH_HEADER_SIZE + ETH_CRC_SIZE &&
        len <= RX_BUF_SIZE) {
      newbuf = kalloc();
    }

    // Replace the buffer if allocation succeeds
    if (newbuf != 0) {
      desc->rdes2 = (uint32)(uint64)newbuf;
    }

    // Configure the receive descriptor
    desc->rdes1 = RX_BUF_SIZE;

    if (i == RX_RING_SIZE - 1)
      desc->rdes1 |= RX_END_RING;

    __sync_synchronize();

    // Return descriptor ownership to NIC
    desc->rdes0 = DESC_OWN;

    // Move to the next descriptor
    rx_next = (rx_next + 1) % RX_RING_SIZE;

    if (newbuf != 0) {
      // Do not hold the receive lock while calling net_rx()
      release(&rx_lock);

      net_rx(buf, len - ETH_CRC_SIZE);

      acquire(&rx_lock);
    }
  }

  __sync_synchronize();

  // Notify NIC to poll the receive ring
  regs[CSR(2)] = 1;

  release(&rx_lock);
}

void tulip_interrupt(void) {
  uint32 status;

  while((status = regs[CSR(5)]) & (CSR5_RI | CSR5_TI)) {
    regs[CSR(5)] = status;
    tulip_rx_drain();
  }
}