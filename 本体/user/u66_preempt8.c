/* 第六十六轮 66.0-mp —— 8 实体抢占式并发轮转验证程序
 * （-nostdlib EL0，经 b64 注入 /home 后 run，只编不内嵌）。
 *
 * preempt(1) 后连续 fork 7 个子，与 pid=1 合计 8 个调度实体，恰好填满
 * SCHED_NPROC=8；全程不调用 yield()，纯靠 10Hz 定时器在 EL0 边界轮转。
 * 每个实体打印自己的 pid 与轮次，最后 pid=1 读 schedstat 核对 live/ctx/expires。
 */
#include "user.h"

static void pc(char c) { char b[2]; b[0] = c; b[1] = 0; u_puts(b); }
static void pdec(long v)
{
    char d[24]; int k = 0;
    if (v < 0) { pc('-'); v = -v; }
    if (!v) d[k++] = '0';
    while (v) { d[k++] = (char)('0' + v % 10); v /= 10; }
    while (k) pc(d[--k]);
}
static void kv(const char *k, long v)
{ u_puts("[R66] "); u_puts(k); u_puts("="); pdec(v); pc('\n'); }
static void mark(long pid, long r)
{
    u_puts("[R66] alive pid="); pdec(pid); u_puts(" r="); pdec(r); pc('\n');
}
static void nap(long rounds)
{
    volatile unsigned long x = 0;
    for (volatile unsigned long i = 0; i < (unsigned long)rounds * 1000000UL; i++)
        x += i;
    (void)x;
}

#define NKIDS 7
#define ROUNDS 2

int main(void)
{
    long pr = u_preempt(1);
    kv("preempt_ret", pr);
    int ok = 0;
    for (int i = 0; i < NKIDS; i++) {
        long c = u_fork();
        if (c == 0) break;              /* 子：不再继续父的 fork 循环，直接进入工作循环 */
        if (c < 0) { kv("fork_fail", i); break; }
        ok++;
    }
    if (u_getpid() == 1) kv("forks_ok", ok);

    for (int r = 0; r < ROUNDS; r++) {
        long me = u_getpid();          /* SVC 顺带重置 EL0 看门狗 */
        mark(me, r);
        nap(120);                      /* 约 1s/轮，跨过 SCHED_SLICE=10 tick 时间片 */
    }

    if (u_getpid() == 1) {
        struct uschedstat s;
        u_schedstat(&s);
        long live = 0, maxpid = 0;
        for (u32 i = 0; i < SCHED_NPROC; i++) {
            if (s.ent[i].pid && s.ent[i].state != S_FREE) {
                live++;
                if ((long)s.ent[i].pid > maxpid) maxpid = (long)s.ent[i].pid;
            }
        }
        kv("live", live);
        kv("max_pid", maxpid);
        kv("ctx", s.ctx_switches);
        kv("expires", s.slice_expires);
        kv("yields", s.yields);
        u_preempt(0);
        sys_exit(0);
    }
    u_procexit(0);
    for (;;) {}
}
