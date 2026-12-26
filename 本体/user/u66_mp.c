/* 第六十六轮 66.0-mp —— 8 进程上限 + 多层 fork（父→子→孙）验证程序
 * （-nostdlib EL0，经 b64 注入 /home 后 run，只编不内嵌，零扰动黄金基线）。
 *
 * 合作式串行验证：初始进程 pid=1 连续 fork 3 个子，每个子再 fork 1 个孙，
 * 形成 3 条「父 → 子 → 孙」三级链，合计分配 7 个进程槽（NPROC=8 才够）。
 * 各级依次 u_wait 回收并检查退出码，最后核对调度视图无残留。
 * 输出 [R66] key=value 供 test_round66.py 独立核对。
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

#define ROUNDS 3

int main(void)
{
    long root = u_getpid();
    kv("root_pid", root);
    if (root != 1) { kv("fail", 1); sys_exit(1); }

    for (int round = 0; round < ROUNDS; round++) {
        long c = u_fork();
        if (c == 0) {
            /* 子分支：fork 自己的子（孙进程），验证多层 fork 与 ppid 链 */
            long cp = u_getpid();
            kv("child_pid", cp);
            kv("child_round", round);
            long g = u_fork();
            if (g == 0) {
                kv("grand_pid", u_getpid());
                kv("grand_round", round);
                u_procexit(20 + round);
            }
            if (g < 0) { kv("grand_fork_fail", round); u_procexit(99); }
            int gs = -1;
            long gw = u_wait(&gs);
            kv("grand_ret", gw);
            kv("grand_status", gs);
            u_procexit(10 + round);
        }
        if (c < 0) { kv("child_fork_fail", round); sys_exit(1); }
        int st = -1;
        long w = u_wait(&st);
        kv("child_ret", w);
        kv("child_status", st);
    }

    struct uschedstat s;
    u_schedstat(&s);
    long live = 0;
    for (u32 i = 0; i < SCHED_NPROC; i++)
        if (s.ent[i].pid && s.ent[i].state != S_FREE) live++;
    kv("final_live", live);
    kv("rounds", ROUNDS);
    sys_exit(0);
}
