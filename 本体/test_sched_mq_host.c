/* 71.0-smp：每 CPU 独立运行队列纯逻辑宿主单测
 * 编译：cc -std=gnu11 -Wall -Werror -Wextra test_sched_mq_host.c sched.c -o /tmp/test_sched_mq_host
 */
#include <stdio.h>
#include <string.h>
#include "sched.h"

static int fails;
#define CHECK(cond, msg) do { \
    if (!(cond)) { printf("FAIL: %s (line %d)\n", msg, __LINE__); fails++; } \
} while (0)

int main(void)
{
    struct sched_mq mq;
    sched_mq_init(&mq, 4);

    CHECK(mq.ncpu == 4, "ncpu=4");
    for (u32 c = 0; c < 4; c++) CHECK(sched_mq_load(&mq, c) == 0, "init load=0");

    /* 1. place 按最少负载分配：8 个进程均匀落到 4 核 */
    for (u32 pid = 1; pid <= 8; pid++)
        CHECK(sched_mq_place(&mq, pid) >= 0, "place pid");
    for (u32 c = 0; c < 4; c++) CHECK(sched_mq_load(&mq, c) == 2, "balanced load=2");
    CHECK(sched_mq_place(&mq, 1) == -1, "duplicate pid rejected");
    CHECK(sched_mq_add(&mq, 0, 0) == -1, "pid 0 rejected");
    CHECK(sched_mq_add(&mq, 4, 99) == -1, "cpu out of range rejected");
    CHECK(sched_mq_cpu_of(&mq, 1) == 0 && sched_mq_cpu_of(&mq, 2) == 1 &&
          sched_mq_cpu_of(&mq, 3) == 2 && sched_mq_cpu_of(&mq, 4) == 3, "cpu_of round-robin");
    CHECK(sched_mq_cpu_of(&mq, 999) == -1, "missing pid cpu_of=-1");

    /* 2. RUNNING 实体不可迁移；RUNNABLE 可迁且统计随行 */
    struct sched_ent *e = sched_mq_find(&mq, 1);
    CHECK(e != 0, "find pid 1");
    sched_mq_set_state(&mq, 1, S_RUNNING);
    mq.rq[0].current = 1;
    CHECK(sched_mq_migrate(&mq, 1, 2) == -1, "RUNNING migrate rejected");
    CHECK(mq.migrations == 0, "no migration counted");
    sched_mq_set_state(&mq, 1, S_RUNNABLE);
    mq.rq[0].current = 0;
    CHECK(sched_mq_migrate(&mq, 1, 2) == 0, "RUNNABLE migrate ok");
    CHECK(mq.migrations == 1, "migrations=1");
    CHECK(sched_mq_cpu_of(&mq, 1) == 2, "moved to cpu2");
    CHECK(sched_mq_load(&mq, 0) == 1 && sched_mq_load(&mq, 2) == 3, "load after migrate");
    CHECK(sched_mq_migrate(&mq, 1, 2) == 0 && mq.migrations == 1, "same-cpu no-op");

    /* 3. 每核独立 tick / yield / pick_next */
    struct sched_ent *n0 = sched_mq_pick_next(&mq, 0);
    CHECK(n0 != 0, "cpu0 pick_next");
    sched_mq_set_state(&mq, n0->pid, S_RUNNING);
    mq.rq[0].current = n0->pid;
    CHECK(sched_mq_tick(&mq, 0) == 0, "tick slice not expired");
    CHECK(sched_mq_tick(&mq, 1) == -1, "cpu1 no RUNNING -> -1");
    n0->slice = 1;              /* 强制下一拍到期（注意槽位不一定是 0） */
    CHECK(sched_mq_tick(&mq, 0) == 1, "slice expiry");
    CHECK(mq.rq[0].slice_expires == 1, "cpu0 slice_expires=1");
    CHECK(mq.rq[1].slice_expires == 0, "cpu1 slice_expires=0");
    u32 before_yields = mq.rq[0].yields;
    u32 y = sched_mq_yield(&mq, 0);
    CHECK(y == 0, "cpu0 sole runnable yields to self");
    CHECK(mq.rq[0].yields == before_yields + 1, "cpu0 yields++");
    CHECK(sched_mq_yield(&mq, 1) == 0, "cpu1 empty yield=0");

    /* 4. 保守负载均衡：差 >=2 迁一个 RUNNABLE 到最闲核；均衡后不动 */
    struct sched_mq lb;
    sched_mq_init(&lb, 4);
    CHECK(sched_mq_add(&lb, 0, 10) == 0 && sched_mq_add(&lb, 0, 11) == 1, "load cpu0=2");
    CHECK(sched_mq_add(&lb, 3, 12) == 0, "load cpu3=1");
    CHECK(sched_mq_balance(&lb) == 1, "max=2 min=0 -> migrate");
    CHECK(lb.migrations == 1 && lb.balances == 1, "balance stats");
    CHECK(sched_mq_load(&lb, 0) == 1 && sched_mq_load(&lb, 1) == 1 &&
          sched_mq_load(&lb, 3) == 1, "balanced 1/1/1");
    CHECK(sched_mq_balance(&lb) == 0, "balanced -> no-op");
    CHECK(sched_mq_add(&lb, 0, 13) >= 0 && sched_mq_add(&lb, 0, 14) >= 0, "load cpu0=3");
    CHECK(sched_mq_balance(&lb) == 1, "max=3 min=1 -> migrate");
    CHECK(lb.migrations == 2 && lb.balances == 3, "balance stats 2");
    CHECK(sched_mq_load(&lb, 0) == 2 && sched_mq_load(&lb, 2) == 1, "balanced 2/1/1/1");
    CHECK(sched_mq_balance(&lb) == 0, "second balance no-op");

    /* 5. remove 清槽 */
    CHECK(sched_mq_cpu_of(&lb, 13) >= 0, "pid 13 present");
    CHECK(sched_mq_remove(&lb, 13) == 0, "remove pid 13");
    CHECK(sched_mq_find(&lb, 13) == 0 && sched_mq_cpu_of(&lb, 13) == -1, "pid 13 gone");
    CHECK(sched_mq_remove(&lb, 999) == -1, "remove missing=-1");

    /* 6. 单核模式（ncpu=1）退化为单队列 */
    struct sched_mq one;
    sched_mq_init(&one, 0);   /* 非法值兜底为 1 */
    CHECK(one.ncpu == 1, "ncpu fallback=1");
    CHECK(sched_mq_place(&one, 1) == 0 && sched_mq_place(&one, 2) == 0, "single cpu place");
    CHECK(sched_mq_balance(&one) == 0, "single cpu no balance");

    if (fails == 0) printf("test_sched_mq_host: ALL PASS\n");
    else printf("test_sched_mq_host: %d FAIL\n", fails);
    return fails ? 1 : 0;
}
