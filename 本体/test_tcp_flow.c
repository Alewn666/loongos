/* tcp.c 协议流程宿主差分：确定性时钟 + 模拟对端，打印完整收发轨迹。
 * 用法：
 *   cc -O2 -DNET_NO_CNT test_tcp_flow.c rust/baseline/tcp.c -o /tmp/tcpflow_c
 *   cc -O2 test_tcp_flow.c rust/host_stubs.c rust/libloongrust_host.a -o /tmp/tcpflow_r
 * 两边输出必须逐字节一致。 */
#include <stdio.h>
#include <string.h>
#include <stdint.h>
#ifdef TCP_HOST_RUST
/* Rust 版通过导出符号提供同一套 API/状态（C 基线仍直接 include tcp.c） */
typedef unsigned char u8; typedef unsigned short u16;
typedef unsigned int u32; typedef unsigned long u64;
#define TCP_F_FIN 0x01
#define TCP_F_SYN 0x02
#define TCP_F_RST 0x04
#define TCP_F_PSH 0x08
#define TCP_F_ACK 0x10
extern u32 t_iss;
int  tcp_available(void);
int  tcp_state(void);
int  tcp_established(void);
int  tcp_connect(u32 ip, u16 port, int timeout_ms);
int  tcp_send(const void *buf, int len);
int  tcp_recv(void *buf, int max, int timeout_ms);
void tcp_close(void);
void tcp_rx(const u8 *ip, int iplen);
void tcp_tick(void);
int  tcp_listen(u16 port);
#else
#include "tcp.c"
#endif

/* NET_NO_CNT 下 tcp.c 用 extern 时钟；这里给确定性虚拟时钟 */
static u64 g_now = 1000000000ull;
u64 cnt_read(void) { return g_now; }
u64 cnt_freq(void) { return 1000000000ull; }   /* 1 tick = 1ns */
volatile u64 tick = 1000;

static u32 g_pip = 0x0a000202u, g_mip = 0x0a00020au;
static u16 g_plport = 80;
u32 net_my_ip(void) { return g_mip; }

static int g_auto = 1;
static u32 g_pseq = 0x50000000u;
static int g_tx_n;

static int cksum(u32 src, u32 dst, const u8 *seg, int len)
{
    u32 s = (src >> 16) + (src & 0xffff) + (dst >> 16) + (dst & 0xffff) + 6 + (u32)len;
    int i = 0;
    for (; i + 1 < len; i += 2) s += ((u32)seg[i] << 8) | seg[i + 1];
    if (i < len) s += (u32)seg[i] << 8;
    while (s >> 16) s = (s & 0xffff) + (s >> 16);
    return (u16)~s;
}

static void put16h(u8 *p, u16 v) { p[0] = (u8)(v >> 8); p[1] = (u8)v; }
static void put32h(u8 *p, u32 v) { p[0]=(u8)(v>>24); p[1]=(u8)(v>>16); p[2]=(u8)(v>>8); p[3]=(u8)v; }
static u16 get16h(const u8 *p) { return (u16)((p[0] << 8) | p[1]); }
static u32 get32h(const u8 *p) { return ((u32)p[0]<<24)|((u32)p[1]<<16)|((u32)p[2]<<8)|p[3]; }

/* 组一个对端→本机的 IP/TCP 段喂给 tcp_rx */
static void feed(u16 sport, u16 dport, u32 seq, u32 ack, u8 flags, const u8 *data, int dlen)
{
    u8 pkt[20 + 20 + 1460];
    int total = 40 + dlen;
    memset(pkt, 0, 40);
    pkt[0] = 0x45; put16h(pkt + 2, (u16)total);
    pkt[8] = 64; pkt[9] = 6;
    put32h(pkt + 12, g_pip); put32h(pkt + 16, g_mip);
    put16h(pkt + 10, (u16)~0 & 0xffff);
    { u32 s = 0; for (int i = 0; i < 20; i += 2) s += get16h(pkt + i);
      while (s >> 16) s = (s & 0xffff) + (s >> 16); put16h(pkt + 10, (u16)~s); }
    u8 *seg = pkt + 20;
    put16h(seg + 0, sport); put16h(seg + 2, dport);
    put32h(seg + 4, seq); put32h(seg + 8, ack);
    seg[12] = 5 << 4; seg[13] = flags;
    put16h(seg + 14, 4096);
    if (dlen) memcpy(seg + 20, data, (size_t)dlen);
    put16h(seg + 16, (u16)cksum(g_pip, g_mip, seg, 20 + dlen));
    tcp_rx(pkt, total);
}

/* 模拟对端：收到本机发出的段后自动回包（可按 g_auto 关闭） */
int ip_send_tcp(u32 dst_ip, const u8 *seg, int len)
{
    (void)dst_ip;
    u16 sport = get16h(seg + 0), dport = get16h(seg + 2);
    u32 seq = get32h(seg + 4), ack = get32h(seg + 8);
    u8 flags = seg[13];
    int dlen = len - 20;
    unsigned h = 2166136261u;
    for (int i = 0; i < dlen; i++) { h ^= seg[20 + i]; h *= 16777619u; }
    printf("  TX %d sport=%u dport=%u seq=%u ack=%u fl=%02x len=%d fnv=%08x\n",
           ++g_tx_n, sport, dport, seq, ack, flags, dlen, h);
    if (!g_auto) return 0;
    if ((flags & (TCP_F_SYN | TCP_F_ACK)) == TCP_F_SYN) {
        u32 pseq = g_pseq++;
        feed(g_plport, sport, pseq, seq + 1, TCP_F_SYN | TCP_F_ACK, 0, 0);
    } else if ((flags & TCP_F_PSH) && dlen > 0) {
        /* 先单独 ACK 收到数据，再回一段同样数据（两段 echo 更接近真机） */
        feed(g_plport, sport, g_pseq, seq + (u32)dlen, TCP_F_ACK, 0, 0);
        u8 rev[64];
        int n = dlen < 64 ? dlen : 64;
        for (int i = 0; i < n; i++) rev[i] = seg[20 + i];
        feed(g_plport, sport, g_pseq, seq + (u32)dlen, TCP_F_ACK | TCP_F_PSH, rev, n);
        g_pseq += (u32)n;
    } else if ((flags & (TCP_F_FIN | TCP_F_ACK)) == (TCP_F_FIN | TCP_F_ACK)) {
        feed(g_plport, sport, g_pseq, seq + 1, TCP_F_ACK, 0, 0);
        feed(g_plport, sport, g_pseq, seq + 1, TCP_F_FIN | TCP_F_ACK, 0, 0);
        g_pseq++;
    }
    return 0;
}

void net_poll(void) { g_now += 1000000ull; }   /* 每次轮询推进 1ms */

static void dump(const char *tag, int r)
{
    int av = tcp_available();
    printf("%s r=%d state=%d est=%d avail=%d\n", tag, r, tcp_state(), tcp_established(), av);
}

int main(void)
{
    printf("== tcp flow diff ==\n");

    /* 1) 主动连接 → 发送 → 接收 echo → 关闭 */
    {
        g_pseq = 0x50000000u; g_tx_n = 0; g_auto = 1; g_now = 1000000000ull;
        int r = tcp_connect(0x0a000202u, 80, 3000);
        dump("connect", r);
        r = tcp_send("hello tcp", 9);
        dump("send", r);
        u8 buf[64]; memset(buf, 0, sizeof buf);
        r = tcp_recv(buf, 64, 500);
        dump("recv1", r);
        printf("  got[%d]=%.*s\n", r, r > 0 ? r : 0, buf);
        r = tcp_recv(buf, 4, 100);
        dump("recv2", r);
        printf("  got=%c%c%c%c\n", buf[0], buf[1], buf[2], buf[3]);
        r = tcp_recv(buf, 64, 100);
        dump("recv3", r);
        tcp_close();
        dump("close", 0);
    }

    /* 2) 被动监听：收 SYN → 回 SYN|ACK → 收 ACK/数据/FIN */
    {
        g_pseq = 0x70000000u; g_tx_n = 0; g_auto = 0; g_now = 2000000000ull;
        int r = tcp_listen(8080);
        dump("listen", r);
        feed(50000, 8080, 1000, 0, TCP_F_SYN, 0, 0);
        dump("after_syn", 0);
        feed(50000, 8080, 1001, t_iss + 1, TCP_F_ACK, 0, 0);
        dump("after_ack", 0);
        feed(50000, 8080, 1001, 0, TCP_F_ACK | TCP_F_PSH, (const u8 *)"abc", 3);
        dump("after_data", 0);
        u8 b[16]; memset(b, 0, sizeof b);
        r = tcp_recv(b, 16, 100);
        dump("recv", r);
        printf("  data=%.*s\n", r > 0 ? r : 0, b);
        feed(50000, 8080, 1004, 0, TCP_F_FIN | TCP_F_ACK, 0, 0);
        dump("after_fin", 0);
        tick = 2500;
        tcp_tick();
        dump("after_tick", 0);
    }

    /* 3) 重复段/乱序段 → 只回 ACK，不重复入缓冲 */
    {
        g_pseq = 0x90000000u; g_tx_n = 0; g_auto = 0; g_now = 3000000000ull;
        tcp_connect(0x0a000202u, 80, 100);   /* g_auto=0：不回应 → 走重传/超时路径 */
        dump("connect_noresp", tcp_state());
        printf("  tx_n=%d now_state=%d avail=%d\n", g_tx_n, tcp_state(), tcp_available());
    }

    /* 4) 发送超时重传（连上后对端不回 ACK） */
    {
        g_pseq = 0xa0000000u; g_tx_n = 0; g_auto = 1; g_now = 4000000000ull;
        tcp_connect(0x0a000202u, 80, 3000);
        g_auto = 0;
        int r = tcp_send("retry-me", 8);
        dump("send_timeout", r);
        printf("  tx_n=%d\n", g_tx_n);
    }

    printf("== done ==\n");
    return 0;
}
