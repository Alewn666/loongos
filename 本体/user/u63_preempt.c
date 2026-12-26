/* 第六十三轮 63.0-pm 用户态抢占验证程序（只编不内嵌，经 b64 注入 /home 后 run）。
 *
 * 判据核心：证明「进程切换真的发生了」——不再是合作式的「父跑完子才跑」。
 *   - 父 pid=1 调 preempt(1) 开启抢占；
 *   - 父 fork 一子；父子各自循环打印自己的标记（P/C），每次迭代 u_yield() 让出；
 *     抢占模式下 yield 触发真帧切换，定时器在 EL0 边界也会按时间片抢占；
 *   - 输出若出现 P/C 交错（而不是 PPPP...CCCC...），即证明两个进程真实并发轮转；
 *   - schedstat 的 ctx_switches > 0、yields > 0 从调度视图侧印证；
 *   - 子 u_procexit(7) 退出，父 u_wait 回收，检查无残留、pid 身份不变、跨 run 零泄漏。
 *
 * 输出 [R63] key=value 供 test_round63.py 独立核对；sys_exit 体面退出。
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
{ u_puts("[R63] "); u_puts(k); u_puts("="); pdec(v); pc('\n'); }

static long count_live(const struct uschedstat *st)
{
    long n = 0;
    for (u32 i = 0; i < SCHED_NPROC; i++)
        if (st->ent[i].pid &&
            (st->ent[i].state == S_RUNNABLE || st->ent[i].state == S_RUNNING ||
             st->ent[i].state == S_SLEEPING || st->ent[i].state == S_ZOMBIE)) n++;
    return n;
}

#define LOOPS 6

int main(void)
{
    kv("pid_before", u_getpid());

    /* 开启用户态抢占：父 pid=1 登记为 RUNNING，现场存好。 */
    long pr = u_preempt(1);
    kv("preempt_ret", pr);

    long pid = u_fork();
    if (pid != 0) kv("fork_ret", pid);

    if (pid == 0) {
        /* ---- 子：与父交替打印 C，靠 yield 真让出 ---- */
        for (int i = 0; i < LOOPS; i++) {
            u_puts("[R63] C "); pdec(i); pc('\n');
            /* 最后一次不再 yield —— 直接在自己的地址空间里 procexit，
               否则yield把CPU让给父后父去wait，子会在父的地址空间里退出，status 丢失。 */
            if (i < LOOPS - 1) u_yield();
        }
        u_procexit(7);
        for (;;) {}
    }

    /* ---- 父：与子交替打印 P ---- */
    if (pid < 0) { kv("fail", 1); u_preempt(0); sys_exit(1); }
    for (int i = 0; i < LOOPS; i++) {
        u_puts("[R63] P "); pdec(i); pc('\n');
        u_yield();
    }

    /* 等子退出并回收 */
    int status = -1;
    long w = u_wait(&status);
    kv("wait_ret", w);
    kv("status", status);

    struct uschedstat st;
    u_schedstat(&st);
    kv("ctx", st.ctx_switches);
    kv("yields", st.yields);
    kv("expires", st.slice_expires);
    u_preempt(0);                 /* 先关回合作式：pid=1 从调度表移除，恢复表外语义 */
    u_schedstat(&st);
    kv("final_live", count_live(&st));   /* 关闭后应为 0：跨 run 零残留 */
    kv("pid_after", u_getpid());

    int pass = 0, fail = 0;
    #define CHK(c) do { if (c) pass++; else fail++; } while (0)
    CHK(pr == 0);
    CHK(pid >= 2);
    CHK(w == pid);
    CHK(status == 7);
    CHK(st.ctx_switches > 0);     /* 发生过失帧切换 */
    CHK(st.yields > 0);
    CHK(count_live(&st) == 0);
    CHK(u_getpid() == 1);
    kv("pass", pass);
    kv("fail", fail);
    sys_exit(fail ? 1 : 0);
    return 0;
}
