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
#define UDP_QUEUE_SIZE 16
#define UDP_MAX_PORTS NPROC

struct udp_packet {
  char *buf;          // 整个 packet 页面的所有权
  int payload_offset; // payload 相对 buf 的偏移
  int payload_len;

  uint32 src_ip;      // 主机字节序
  uint16 src_port;    // 主机字节序
};

struct udp_port {
  int used;
  uint16 port;

  struct udp_packet queue[UDP_QUEUE_SIZE];
  int head;
  int tail;
  int count;
};

static struct spinlock udp_lock;
static struct udp_port udp_ports[UDP_MAX_PORTS];

// xv6's ethernet and IP addresses
static uint8 local_mac[ETHADDR_LEN] = { 0x52, 0x54, 0x00, 0x12, 0x34, 0x56 };
static uint32 local_ip = MAKE_IP_ADDR(10, 0, 2, 15);

// qemu host's ethernet address.
static uint8 host_mac[ETHADDR_LEN] = { 0x52, 0x55, 0x0a, 0x00, 0x02, 0x02 };

static struct spinlock netlock;

void
netinit(void)
{
  initlock(&netlock, "netlock");
  initlock(&udp_lock, "udp");
  memset(udp_ports, 0, sizeof(udp_ports));
}

/*
 * 调用者必须持有 udp_lock。
 */
static int
udp_find_port(uint16 port)
{
  for(int i = 0; i < UDP_MAX_PORTS; i++){
    if(udp_ports[i].used && udp_ports[i].port == port)
      return i;
  }

  return -1;
}

/*
 * 调用者必须持有 udp_lock。
 */
static int
udp_find_free_port(void)
{
  for(int i = 0; i < UDP_MAX_PORTS; i++){
    if(!udp_ports[i].used)
      return i;
  }

  return -1;
}

//
// bind(int port)
// prepare to receive UDP packets address to the port,
// i.e. allocate any queues &c needed.
//
uint64
sys_bind(void)
{
  int raw_port;
  uint16 port;
  int idx;

  argint(0, &raw_port);
  port = (uint16)raw_port;

  acquire(&udp_lock);

  /*
   * 重复绑定同一端口时直接视为成功。
   */
  idx = udp_find_port(port);
  if(idx >= 0){
    release(&udp_lock);
    return 0;
  }

  idx = udp_find_free_port();
  if(idx < 0){
    release(&udp_lock);
    return -1;
  }

  udp_ports[idx].used = 1;
  udp_ports[idx].port = port;
  udp_ports[idx].head = 0;
  udp_ports[idx].tail = 0;
  udp_ports[idx].count = 0;

  memset(udp_ports[idx].queue, 0,
         sizeof(udp_ports[idx].queue));

  release(&udp_lock);
  return 0;
}

//
// unbind(int port)
// release any resources previously created by bind(port);
// from now on UDP packets addressed to port should be dropped.
//
uint64
sys_unbind(void)
{
  //
  // Optional: Your code here.
  //

  return 0;
}

//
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
  int raw_port;
  int maxlen;

  uint64 user_src_ip;
  uint64 user_src_port;
  uint64 user_buf;

  uint16 port;
  int idx;
  int n;
  int failed = 0;

  struct udp_packet pkt;
  struct proc *p = myproc();

  argint(0, &raw_port);
  argaddr(1, &user_src_ip);
  argaddr(2, &user_src_port);
  argaddr(3, &user_buf);
  argint(4, &maxlen);

  if(maxlen < 0)
    return -1;

  port = (uint16)raw_port;

  acquire(&udp_lock);

  idx = udp_find_port(port);
  if(idx < 0){
    release(&udp_lock);
    return -1;
  }

  /*
   * 使用 while，而不是 if。
   * 被唤醒后必须重新检查条件。
   */
  while(udp_ports[idx].count == 0){
    if(killed(p)){
      release(&udp_lock);
      return -1;
    }

    sleep(&udp_ports[idx], &udp_lock);
  }

  /*
   * 把队首元数据复制到局部变量。
   */
  pkt = udp_ports[idx].queue[udp_ports[idx].head];

  memset(&udp_ports[idx].queue[udp_ports[idx].head],
         0,
         sizeof(struct udp_packet));

  udp_ports[idx].head =
      (udp_ports[idx].head + 1) % UDP_QUEUE_SIZE;
  udp_ports[idx].count--;

  release(&udp_lock);

  n = pkt.payload_len;
  if(n > maxlen)
    n = maxlen;

  /*
   * 返回源 IPv4 地址。
   */
  if(copyout(p->pagetable,
             user_src_ip,
             (char *)&pkt.src_ip,
             sizeof(pkt.src_ip)) < 0)
    failed = 1;

  /*
   * 返回源 UDP 端口。
   */
  if(!failed &&
     copyout(p->pagetable,
             user_src_port,
             (char *)&pkt.src_port,
             sizeof(pkt.src_port)) < 0)
    failed = 1;

  /*
   * 返回 UDP payload。
   */
  if(!failed &&
     copyout(p->pagetable,
             user_buf,
             pkt.buf + pkt.payload_offset,
             n) < 0)
    failed = 1;

  /*
   * 数据包已经从队列删除，无论 copyout 是否成功都必须释放。
   */
  kfree(pkt.buf);

  if(failed)
    return -1;

  return n;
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
  while (nleft > 1)  {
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
  if(total > PGSIZE)
    return -1;

  char *buf = kalloc();
  if(buf == 0){
    printf("sys_send: kalloc failed\n");
    return -1;
  }
  memset(buf, 0, PGSIZE);

  struct eth *eth = (struct eth *) buf;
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
  if(copyin(p->pagetable, payload, bufaddr, len) < 0){
    kfree(buf);
    printf("send: copyin failed\n");
    return -1;
  }

  e1000_transmit(buf, total);

  return 0;
}

void
ip_rx(char *buf, int len)
{
  struct eth *eth;
  struct ip *ip;
  struct udp *udp;
  uint16 dport;
  uint16 sport;
  uint16 ulen;
  int payload_len;
  int payload_offset;
  int idx;

  /*
   * 不要删除：评分脚本依赖这一输出。
   */
  static int seen_ip = 0;
  if(seen_ip == 0)
    printf("ip_rx: received an IP packet\n");
  seen_ip = 1;

  /*
   * 至少应包含 Ethernet + IP + UDP。
   */
  if(len < sizeof(struct eth) +
           sizeof(struct ip) +
           sizeof(struct udp)){
    kfree(buf);
    return;
  }

  eth = (struct eth *)buf;
  ip = (struct ip *)(eth + 1);

  /*
   * 只接收 UDP。
   */
  if(ip->ip_p != IPPROTO_UDP){
    kfree(buf);
    return;
  }

  udp = (struct udp *)(ip + 1);

  ulen = ntohs(udp->ulen);

  /*
   * UDP length 包括 UDP header 自身。
   */
  if(ulen < sizeof(struct udp)){
    kfree(buf);
    return;
  }

  /*
   * 检查 UDP 声称的长度是否超过实际收到的 frame。
   */
  if(sizeof(struct eth) + sizeof(struct ip) + ulen > len){
    kfree(buf);
    return;
  }

  dport = ntohs(udp->dport);
  sport = ntohs(udp->sport);

  payload_len = ulen - sizeof(struct udp);
  payload_offset =
      sizeof(struct eth) +
      sizeof(struct ip) +
      sizeof(struct udp);

  acquire(&udp_lock);

  idx = udp_find_port(dport);

  /*
   * 端口没有 bind，丢弃。
   */
  if(idx < 0){
    release(&udp_lock);
    kfree(buf);
    return;
  }

  /*
   * 每个端口最多排队 16 个包。
   */
  if(udp_ports[idx].count >= UDP_QUEUE_SIZE){
    release(&udp_lock);
    kfree(buf);
    return;
  }

  struct udp_packet *pkt =
      &udp_ports[idx].queue[udp_ports[idx].tail];

  pkt->buf = buf;
  pkt->payload_offset = payload_offset;
  pkt->payload_len = payload_len;
  pkt->src_ip = ntohl(ip->ip_src);
  pkt->src_port = sport;

  udp_ports[idx].tail =
      (udp_ports[idx].tail + 1) % UDP_QUEUE_SIZE;
  udp_ports[idx].count++;

  /*
   * 唤醒正在等待这个端口的 recv。
   */
  wakeup(&udp_ports[idx]);

  release(&udp_lock);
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

  if(seen_arp){
    kfree(inbuf);
    return;
  }
  printf("arp_rx: received an ARP packet\n");
  seen_arp = 1;

  struct eth *ineth = (struct eth *) inbuf;
  struct arp *inarp = (struct arp *) (ineth + 1);

  char *buf = kalloc();
  if(buf == 0)
    panic("send_arp_reply");
  
  struct eth *eth = (struct eth *) buf;
  memmove(eth->dhost, ineth->shost, ETHADDR_LEN); // ethernet destination = query source
  memmove(eth->shost, local_mac, ETHADDR_LEN); // ethernet source = xv6's ethernet address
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

  e1000_transmit(buf, sizeof(*eth) + sizeof(*arp));

  kfree(inbuf);
}

void
net_rx(char *buf, int len)
{
  struct eth *eth = (struct eth *) buf;

  if(len >= sizeof(struct eth) + sizeof(struct arp) &&
     ntohs(eth->type) == ETHTYPE_ARP){
    arp_rx(buf);
  } else if(len >= sizeof(struct eth) + sizeof(struct ip) &&
     ntohs(eth->type) == ETHTYPE_IP){
    ip_rx(buf, len);
  } else {
    kfree(buf);
  }
}
