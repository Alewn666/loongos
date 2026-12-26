/* 第六十三轮 63.0-pm —— 定时器真抢占验证程序（只编不内嵌，经 b64 注入 /home 后 run）。
 *
 * 与 u63（yield 主动让出）不同，本程序验证「不主动让出，定时器也能按时间片抢占」：
 *   - 父 preempt(1) 开启抢占，fork 一子；
 *   - 父子各自进入 3 轮循环，每轮打印 begin/end，中间 nanosleep(1.1s) 忙等消耗时间；
 *     全程不调用 yield()，只靠定时器 10Hz 时间片（SCHED_SLICE=10 tick≈1s）自动抢占；
 *   - 若输出出现父/子交错（P begin 0, C begin 0, P end 0, C end 0 ...）且 expires>0，
 *     即证明定时器真抢占生效——这是协作式 yield 做不到的。
 *
 * 判据由 test_round63.py 独立核对输出交错 + [R64] expires>0 + ctx>0。
 */
#include "user.h"
#include "../sched.h"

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
{ u_puts("[R64] "); u_puts(k); u_puts("="); pdec(v); pc('\n'); }
static void mark(char who, const char *tag, long i)
{
    u_puts("[R64] "); pc(who); pc(' '); u_puts(tag); pc(' '); pdec(i); pc('\n');
}
/* 纯用户态忙等（必须在 EL0 跑，不能在内核 syscall 里——定时器只抢 EL0）。
   volatile 防优化；迭代数控制在 TCG 下约 1~2 秒一轮，别超 30 秒看门狗。 */
static void nap(long rounds)
{
    volatile unsigned long x = 0;
    for (volatile unsigned long i = 0; i < (unsigned long)rounds * 1000000UL; i++)
        x += i;
    (void)x;
}

#define ROUNDS 3

int main(void)
{
    long pr = u_preempt(1);
    kv("preempt_ret", pr);

    long pid = u_fork();
    if (pid == 0) {
        /* 子：忙等，不 yield */
        for (int i = 0; i < ROUNDS; i++) {
            mark('C', "begin", i);
            nap(100);
            mark('C', "end", i);
        }
        u_procexit(9);
        for (;;) {}
    }
    if (pid < 0) { u_preempt(0); sys_exit(1); }

    /* 父：忙等，不 yield */
    for (int i = 0; i < ROUNDS; i++) {
        mark('P', "begin", i);
        nap(100);
        mark('P', "end", i);
    }

    int status = -1;
    long w = u_wait(&status);
    kv("wait_ret", w);
    kv("status", status);

    struct uschedstat st;
    u_schedstat(&st);
    kv("ctx", st.ctx_switches);
    kv("expires", st.slice_expires);
    kv("yields", st.yields);
    u_preempt(0);
    sys_exit(0);
    return 0;
}
