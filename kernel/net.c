#include "types.h"
#include "param.h"
#include "memlayout.h"
#include "riscv.h"
#include "spinlock.h"
#include "proc.h"
#include "defs.h"
#include "fs.h"
#include "sleeplock.h"
#include "file.h"
#include "net.h"

// xv6's ethernet MAC and IP addresses.
// these are determined by qemu.
static uint8 local_mac[ETHADDR_LEN] = {0x52, 0x54, 0x00, 0x12, 0x34, 0x56};
static uint32 local_ip = MAKE_IP_ADDR(10, 0, 2, 15);

// qemu host's ethernet address.
static uint8 host_mac[ETHADDR_LEN] = {0x52, 0x55, 0x0a, 0x00, 0x02, 0x02};

static struct spinlock netlock;

// Limits for the per-port receive queues
#define MAX_PORTS      16
#define PORT_QUEUE_LEN 16

struct pkt {
  char *buffer;
  int len;
};

struct port {
  int bound;
  uint16 num;
  struct pkt q[PORT_QUEUE_LEN];
  int head;
  int count;
};

static struct port ports[MAX_PORTS];

void
netinit(void)
{
  initlock(&netlock, "netlock");
}

// Return the bound port entry for num or 0 if not bound
static struct port *
port_lookup(uint16 num)
{
  for (int i = 0; i < MAX_PORTS; i++)
    if (ports[i].bound && ports[i].num == num)
      return &ports[i];

  return 0;
}

// free every queued packet and reset queue
static void
port_flush(struct port *p)
{
  while (p->count > 0) {
    kfree(p->q[p->head].buffer);
    p->head = (p->head + 1) % PORT_QUEUE_LEN;
    p->count--;
  }
  p->head = 0;
}

//
// bind(int port)
// prepare to receive UDP packets address to the port,
// i.e. allocate any queues &c needed.
//
uint64
sys_bind(void)
{
  int num;
  argint(0, &num);

  if (num <= 0 || num > 0xffff)
    return -1;

  acquire(&netlock);
  if (port_lookup(num)) {
    release(&netlock);
    return -1;
  }

  for (int i = 0; i < MAX_PORTS; i++)
    if (!ports[i].bound) {
      ports[i].bound = 1;
      ports[i].num = num;
      ports[i].head = 0;
      ports[i].count = 0;
      release(&netlock);
      return 0;
    }
  release(&netlock);
  return -1;
}

//
// unbind(int port)
// release any resources previously created by bind(port);
// from now on UDP packets addressed to port should be dropped.
//
uint64
sys_unbind(void)
{
  int num;
  argint(0, &num);

  acquire(&netlock);

  struct port *p = port_lookup(num);

  if (p == 0) {
    release(&netlock);
    return -1;
  }

  port_flush(p);
  p->bound = 0;
  wakeup(p);
  release(&netlock);

  return 0;
}

// Pop the oldest packet of port
static struct pkt
port_dequeue(struct port *p)
{
  struct pkt pkt = p->q[p->head];
  p->head = (p->head + 1) % PORT_QUEUE_LEN;
  p->count--;
  return pkt;
}

static int
port_wait_pop(uint16 num, struct pkt *out)
{
  acquire(&netlock);
  for (;;) {
    struct port *p = port_lookup(num);
    if (p == 0 || killed(myproc())) {
      release(&netlock);
      return -1;
    }

    if (p->count > 0) {
      *out = port_dequeue(p);
      release(&netlock);
      return 0;
    }

    sleep_prepare(p);
    release(&netlock);
    sleep();
    acquire(&netlock);
  }
}

// recv(int dport, int *src, short *sport, char *buf, int maxlen)
// if there's a received UDP packet already queued that was
// addressed to dport, then return it.
// otherwise wait for such a packet.
//
// sets *src to the IP source address.
// sets *sport to the UDP source port.
// copies up to maxlen bytes of UDP payload to buf.
// returns the number of bytes copied,
// and -1 if there was an error.
//
// dport, *src, and *sport are host byte order.
// bind(dport) must previously have been called.
//
uint64
sys_recv(void)
{
  int dport;
  uint64 srcaddr, sportaddr, bufaddr;
  int maxlen;

  argint(0, &dport);
  argaddr(1, &srcaddr);
  argaddr(2, &sportaddr);
  argaddr(3, &bufaddr);
  argint(4, &maxlen);

  if (dport <= 0 || dport > 0xffff || maxlen < 0)
    return -1;

  struct pkt pkt;
  if (port_wait_pop(dport, &pkt) < 0)
    return -1;

  // From here on the buffer is ours alone: no lock needed.
  struct ip *ip = (struct ip *)(pkt.buffer + sizeof(struct eth));
  struct udp *udp = (struct udp *)(ip + 1);
  uint32 src = ntohl(ip->ip_src);
  uint16 sport = ntohs(udp->sport);

  int payload_len = ntohs(udp->ulen) - sizeof(struct udp);
  int n = payload_len < maxlen ? payload_len : maxlen; // truncate to maxlen

  struct proc *p = myproc();
  int ok =
    copyout(p->pagetable, p->sz, srcaddr, (char *)&src, sizeof(src)) >= 0 &&
    copyout(p->pagetable, p->sz, sportaddr, (char *)&sport, sizeof(sport)) >=
      0 &&
    copyout(p->pagetable, p->sz, bufaddr, (char *)(udp + 1), n) >= 0;

  kfree(pkt.buffer); // freed on both success and failure paths
  return ok ? n : -1;
}

// This code is lifted from FreeBSD's ping.c, and is copyright by the Regents
// of the University of California.
static unsigned short
in_cksum(const unsigned char *addr, int len)
{
  int nleft = len;
  const unsigned short *w = (const unsigned short *)addr;
  unsigned int sum = 0;
  unsigned short answer = 0;

  /*
   * Our algorithm is simple, using a 32 bit accumulator (sum), we add
   * sequential 16 bit words to it, and at the end, fold back all the
   * carry bits from the top 16 bits into the lower 16 bits.
   */
  while (nleft > 1) {
    sum += *w++;
    nleft -= 2;
  }

  /* mop up an odd byte, if necessary */
  if (nleft == 1) {
    *(unsigned char *)(&answer) = *(const unsigned char *)w;
    sum += answer;
  }

  /* add back carry outs from top 16 bits to low 16 bits */
  sum = (sum & 0xffff) + (sum >> 16);
  sum += (sum >> 16);
  /* guaranteed now that the lower 16 bits of sum are correct */

  answer = ~sum; /* truncate to 16 bits */
  return answer;
}

//
// send(int sport, int dst, int dport, char *buf, int len)
//
uint64
sys_send(void)
{
  struct proc *p = myproc();
  int sport;
  int dst;
  int dport;
  uint64 bufaddr;
  int len;

  argint(0, &sport);
  argint(1, &dst);
  argint(2, &dport);
  argaddr(3, &bufaddr);
  argint(4, &len);

  int total = len + sizeof(struct eth) + sizeof(struct ip) + sizeof(struct udp);
  if (total > PGSIZE)
    return -1;

  char *buf = kalloc();
  if (buf == 0) {
    printk("sys_send: kalloc failed\n");
    return -1;
  }
  memset(buf, 0, PGSIZE);

  struct eth *eth = (struct eth *)buf;
  memmove(eth->dhost, host_mac, ETHADDR_LEN);
  memmove(eth->shost, local_mac, ETHADDR_LEN);
  eth->type = htons(ETHTYPE_IP);

  struct ip *ip = (struct ip *)(eth + 1);
  ip->ip_vhl = 0x45; // version 4, header length 4*5
  ip->ip_tos = 0;
  ip->ip_len = htons(sizeof(struct ip) + sizeof(struct udp) + len);
  ip->ip_id = 0;
  ip->ip_off = 0;
  ip->ip_ttl = 100;
  ip->ip_p = IPPROTO_UDP;
  ip->ip_src = htonl(local_ip);
  ip->ip_dst = htonl(dst);
  ip->ip_sum = in_cksum((unsigned char *)ip, sizeof(*ip));

  struct udp *udp = (struct udp *)(ip + 1);
  udp->sport = htons(sport);
  udp->dport = htons(dport);
  udp->ulen = htons(len + sizeof(struct udp));

  char *payload = (char *)(udp + 1);
  if (copyin(p->pagetable, p->sz, payload, bufaddr, len) < 0) {
    kfree(buf);
    printk("send: copyin failed\n");
    return -1;
  }

  tulip_xmit(buf, total);

  return 0;
}

// Total bytes of Ethernet + IP + UDP headers
#define UDP_HDRS_LEN                                                           \
  (sizeof(struct eth) + sizeof(struct ip) + sizeof(struct udp))

// Append a packet to the port's ring. Caller must hold netlock
static int
port_enqueue(struct port *p, char *buffer, int len)
{
  if (p->count >= PORT_QUEUE_LEN)
    return -1;

  int tail = (p->head + p->count) % PORT_QUEUE_LEN;
  p->q[tail].buffer = buffer;
  p->q[tail].len = len;
  p->count++;
  return 0;
}

// True if buffer holds a well-formed UDP datagram
static int
udp_frame_ok(char *buffer, int len)
{
  if (len < (int)UDP_HDRS_LEN)
    return 0;

  struct ip *ip = (struct ip *)(buffer + sizeof(struct eth));

  if (ip->ip_p != IPPROTO_UDP)
    return 0;

  struct udp *udp = (struct udp *)(ip + 1);
  int ulen = ntohs(udp->ulen);

  return ulen >= (int)sizeof(struct udp) &&
         (int)(sizeof(struct eth) + sizeof(struct ip)) + ulen <= len;
}

void
ip_rx(char *buf, int len)
{
  // don't delete this printk; make grade depends on it.
  static int seen_ip = 0;
  if (seen_ip == 0)
    printk("ip_rx: received an IP packet\n");
  seen_ip = 1;

  if (!udp_frame_ok(buf, len)) {
    kfree(buf);
    return;
  }

  struct ip *ip = (struct ip *)(buf + sizeof(struct eth));
  struct udp *udp = (struct udp *)(ip + 1);
  uint16 dport = ntohs(udp->dport);

  acquire(&netlock);
  struct port *p = port_lookup(dport);

  if (p == 0 || port_enqueue(p, buf, len) < 0) {
    release(&netlock);
    kfree(buf);
    return;
  }
  wakeup(p);
  release(&netlock);
}

//
// send an ARP reply packet to tell qemu to map
// xv6's ip address to its ethernet address.
// this is the bare minimum needed to persuade
// qemu to send IP packets to xv6; the real ARP
// protocol is more complex.
//
void
arp_rx(char *inbuf)
{
  static int seen_arp = 0;

  if (seen_arp) {
    kfree(inbuf);
    return;
  }
  printk("arp_rx: received an ARP packet\n");
  seen_arp = 1;

  struct eth *ineth = (struct eth *)inbuf;
  struct arp *inarp = (struct arp *)(ineth + 1);

  char *buf = kalloc();
  if (buf == 0)
    panic("send_arp_reply");

  struct eth *eth = (struct eth *)buf;
  memmove(eth->dhost, ineth->shost,
          ETHADDR_LEN); // ethernet destination = query source
  memmove(eth->shost, local_mac,
          ETHADDR_LEN); // ethernet source = xv6's ethernet address
  eth->type = htons(ETHTYPE_ARP);

  struct arp *arp = (struct arp *)(eth + 1);
  arp->hrd = htons(ARP_HRD_ETHER);
  arp->pro = htons(ETHTYPE_IP);
  arp->hln = ETHADDR_LEN;
  arp->pln = sizeof(uint32);
  arp->op = htons(ARP_OP_REPLY);

  memmove(arp->sha, local_mac, ETHADDR_LEN);
  arp->sip = htonl(local_ip);
  memmove(arp->tha, ineth->shost, ETHADDR_LEN);
  arp->tip = inarp->sip;

  tulip_xmit(buf, sizeof(*eth) + sizeof(*arp));

  kfree(inbuf);
}

//
// the tulip driver should call net_rx() for each
// packet received. net_rx() always calls kfree(buf).
//
void
net_rx(char *buf, int len)
{
  struct eth *eth = (struct eth *)buf;

  if (len >= sizeof(struct eth) + sizeof(struct arp) &&
      ntohs(eth->type) == ETHTYPE_ARP) {
    arp_rx(buf);
  } else if (len >= sizeof(struct eth) + sizeof(struct ip) &&
             ntohs(eth->type) == ETHTYPE_IP) {
    ip_rx(buf, len);
  } else {
    printk("net_rx: unknown ether type %x\n", ntohs(eth->type));
    kfree(buf);
  }
}
