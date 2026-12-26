/* LoongOS 58.0-B —— 调度器纯逻辑（见 sched.h 的设计取舍）
 * freestanding；只用自有循环，不依赖 libc / MMIO / kmalloc，宿主可 -Werror 编译。
 */
#include "sched.h"

static void szero(void *p, u32 n)
{
    u8 *b = (u8 *)p;
    for (u32 i = 0; i < n; i++) b[i] = 0;
}

void sched_init(struct scheduler *s)
{
    if (!s) return;
    szero(s, sizeof *s);
}

struct sched_ent *sched_find(struct scheduler *s, u32 pid)
{
    if (!s || pid == 0) return 0;
    for (u32 i = 0; i < SCHED_NPROC; i++)
        if (s->ent[i].state != S_FREE && s->ent[i].pid == pid)
            return &s->ent[i];
    return 0;
}

int sched_add(struct scheduler *s, u32 pid)
{
    if (!s || pid == 0) return -1;
    if (sched_find(s, pid)) return -1;              /* 重复 pid 拒绝 */
    for (u32 i = 0; i < SCHED_NPROC; i++) {
        if (s->ent[i].state == S_FREE) {
            s->ent[i].pid = pid;
            s->ent[i].state = S_RUNNABLE;
            s->ent[i].slice = SCHED_SLICE;
            s->ent[i].ticks_run = 0;
            s->ent[i].switches = 0;
            return (int)i;
        }
    }
    return -1;                                      /* 表满 */
}

int sched_remove(struct scheduler *s, u32 pid)
{
    struct sched_ent *e = sched_find(s, pid);
    if (!e) return -1;
    if (s->current == pid) s->current = 0;
    e->state = S_FREE;
    e->pid = 0;
    return 0;
}

int sched_set_state(struct scheduler *s, u32 pid, u32 st)
{
    struct sched_ent *e = sched_find(s, pid);
    if (!e) return -1;
    if (st == S_FREE) return -1;                    /* 释放只能走 sched_remove */
    if (st > S_ZOMBIE) return -1;                   /* 非法状态值 */
    if (e->state == S_ZOMBIE) return -1;            /* 僵尸不可再迁移，只能 remove */
    e->state = st;
    return 0;
}

struct sched_ent *sched_pick_next(struct scheduler *s)
{
    if (!s) return 0;
    for (u32 k = 0; k < SCHED_NPROC; k++) {
        u32 i = (s->next_slot + k) % SCHED_NPROC;
        if (s->ent[i].state == S_RUNNABLE) {
            s->next_slot = (i + 1) % SCHED_NPROC;   /* 下次从下一个槽开始 → 轮转公平 */
            return &s->ent[i];
        }
    }
    return 0;
}

int sched_tick(struct scheduler *s)
{
    if (!s || s->current == 0) return -1;
    struct sched_ent *e = sched_find(s, s->current);
    if (!e || e->state != S_RUNNING) return -1;
    e->ticks_run++;
    if (e->slice > 0) e->slice--;
    if (e->slice == 0) {
        e->slice = SCHED_SLICE;
        s->slice_expires++;
        return 1;
    }
    return 0;
}

u32 sched_yield(struct scheduler *s)
{
    if (!s || s->current == 0) return 0;
    struct sched_ent *cur = sched_find(s, s->current);
    if (!cur || cur->state != S_RUNNING) return 0;
    u32 slot = (u32)(cur - s->ent);                 /* 当前进程所在槽号 */
    cur->state = S_RUNNABLE;                        /* 放弃 CPU，回到就绪队列 */
    s->yields++;
    /* 从自己的下一个槽开始选：否则 next_slot 若正指向本槽会重新选中自己（实测抓到）。 */
    s->next_slot = (slot + 1) % SCHED_NPROC;
    struct sched_ent *nxt = sched_pick_next(s);
    if (!nxt || nxt == cur) {                       /* 无其它就绪者：原进程继续跑，不算真切换 */
        cur->state = S_RUNNING;
        s->current = cur->pid;
        return 0;
    }
    s->ctx_switches++;
    nxt->state = S_RUNNING;
    nxt->switches++;
    s->current = nxt->pid;
    return nxt->pid;
}

/* ============================================================================
 * 71.0-smp：每 CPU 独立运行队列 + 跨核迁移 / 保守负载均衡
 * 纯逻辑层：不含任何 MMIO / 锁 / 硬件寄存器，宿主可 -Wall -Werror 单测。
 * ========================================================================== */
static u32 mq_valid_cpu(const struct sched_mq *mq, u32 cpu)
{
    return mq && cpu < mq->ncpu && mq->ncpu <= SCHED_MAX_CPU;
}

void sched_mq_init(struct sched_mq *mq, u32 ncpu)
{
    if (!mq) return;
    szero(mq, sizeof *mq);
    if (ncpu == 0 || ncpu > SCHED_MAX_CPU) ncpu = 1;
    mq->ncpu = ncpu;
    for (u32 c = 0; c < ncpu; c++) sched_init(&mq->rq[c]);
}

int sched_mq_add(struct sched_mq *mq, u32 cpu, u32 pid)
{
    if (!mq_valid_cpu(mq, cpu) || pid == 0) return -1;
    if (sched_mq_find(mq, pid)) return -1;          /* pid 全局唯一，禁止重复入队 */
    return sched_add(&mq->rq[cpu], pid);            /* 返回槽号 0..N-1，满则 -1 */
}

int sched_mq_remove(struct sched_mq *mq, u32 pid)
{
    if (!mq) return -1;
    for (u32 c = 0; c < mq->ncpu; c++)
        if (sched_remove(&mq->rq[c], pid) == 0) return 0;
    return -1;
}

int sched_mq_set_state(struct sched_mq *mq, u32 pid, u32 st)
{
    if (!mq) return -1;
    for (u32 c = 0; c < mq->ncpu; c++)
        if (sched_find(&mq->rq[c], pid))
            return sched_set_state(&mq->rq[c], pid, st);
    return -1;
}

struct sched_ent *sched_mq_find(struct sched_mq *mq, u32 pid)
{
    if (!mq || pid == 0) return 0;
    for (u32 c = 0; c < mq->ncpu; c++) {
        struct sched_ent *e = sched_find(&mq->rq[c], pid);
        if (e) return e;
    }
    return 0;
}

int sched_mq_cpu_of(struct sched_mq *mq, u32 pid)
{
    if (!mq || pid == 0) return -1;
    for (u32 c = 0; c < mq->ncpu; c++)
        if (sched_find(&mq->rq[c], pid)) return (int)c;
    return -1;
}

u32 sched_mq_load(struct sched_mq *mq, u32 cpu)
{
    if (!mq_valid_cpu(mq, cpu)) return 0;
    u32 n = 0;
    for (u32 i = 0; i < SCHED_NPROC; i++) {
        u32 st = mq->rq[cpu].ent[i].state;
        if (st == S_RUNNABLE || st == S_RUNNING) n++;
    }
    return n;
}

int sched_mq_place(struct sched_mq *mq, u32 pid)
{
    if (!mq || pid == 0 || sched_mq_find(mq, pid)) return -1;
    u32 best = 0;
    for (u32 c = 1; c < mq->ncpu; c++)
        if (sched_mq_load(mq, c) < sched_mq_load(mq, best)) best = c;
    return sched_mq_add(mq, best, pid) < 0 ? -1 : (int)best;
}

int sched_mq_migrate(struct sched_mq *mq, u32 pid, u32 dst)
{
    if (!mq_valid_cpu(mq, dst) || pid == 0) return -1;
    int src = sched_mq_cpu_of(mq, pid);
    if (src < 0) return -1;
    struct sched_ent *e = sched_find(&mq->rq[(u32)src], pid);
    if (!e || e->state == S_RUNNING) return -1;     /* 正在跑的现场在 src 核，不可直接搬 */
    if ((u32)src == dst) return 0;                  /* 已在目标核，不算迁移 */
    struct scheduler *dq = &mq->rq[dst];
    for (u32 i = 0; i < SCHED_NPROC; i++) {
        if (dq->ent[i].state != S_FREE) continue;
        dq->ent[i] = *e;                            /* 整实体搬移：时间片/统计随行 */
        szero(e, sizeof *e);                        /* 源槽清空（state=S_FREE, pid=0） */
        mq->migrations++;
        return 0;
    }
    return -1;                                      /* 目标核 runqueue 满 */
}

int sched_mq_balance(struct sched_mq *mq)
{
    if (!mq || mq->ncpu < 2) return 0;
    mq->balances++;
    u32 maxc = 0, minc = 0;
    for (u32 c = 1; c < mq->ncpu; c++) {
        if (sched_mq_load(mq, c) > sched_mq_load(mq, maxc)) maxc = c;
        if (sched_mq_load(mq, c) < sched_mq_load(mq, minc)) minc = c;
    }
    if (maxc == minc ||
        sched_mq_load(mq, maxc) - sched_mq_load(mq, minc) < SCHED_LB_IMBALANCE)
        return 0;
    /* 从最忙核选一个 RUNNABLE（跳过 RUNNING 与阻塞/僵尸） */
    struct scheduler *sq = &mq->rq[maxc];
    for (u32 k = 0; k < SCHED_NPROC; k++) {
        u32 i = (sq->next_slot + k) % SCHED_NPROC;
        if (sq->ent[i].state == S_RUNNABLE &&
            sched_mq_migrate(mq, sq->ent[i].pid, minc) == 0)
            return 1;
    }
    return 0;
}

struct sched_ent *sched_mq_pick_next(struct sched_mq *mq, u32 cpu)
{
    return mq_valid_cpu(mq, cpu) ? sched_pick_next(&mq->rq[cpu]) : 0;
}

int sched_mq_tick(struct sched_mq *mq, u32 cpu)
{
    return mq_valid_cpu(mq, cpu) ? sched_tick(&mq->rq[cpu]) : -1;
}

u32 sched_mq_yield(struct sched_mq *mq, u32 cpu)
{
    return mq_valid_cpu(mq, cpu) ? sched_yield(&mq->rq[cpu]) : 0;
}
