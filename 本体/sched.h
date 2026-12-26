/* LoongOS 第五十八轮 B 子里程碑（58.0-B）—— 单核抢占式调度地基：纯调度逻辑
 * ---------------------------------------------------------------------------
 * 演进路线把「抢占式调度」列为 2.3 shell 迁出与多用户程序并发的前置。真·抢占
 * （在 IRQ 里切用户进程帧）依赖独立内核栈、fs scratch 加锁等前置，按用户排期
 * 后置；本轮先落地可独立验收的调度地基：五态状态机 + 时间片 + 轮转 runqueue +
 * 可观测统计。与 proc.c（进程槽位/地址空间）平行，sched.c 只做「谁该跑」的决策，
 * 不碰 MMIO / 页表 / 异常帧，因此宿主可用 -std=gnu11 -Werror 独立单测。
 *
 * 设计取舍（沿用 54~58 轮一致的「地基先行 + 可复现判据 + 零扰动」）：
 *   ① 纯逻辑：struct scheduler 固定静态数组，无 malloc / 无 libc / 无硬件；
 *   ② 五态机对齐路线 58.0-B 的 RUNNABLE/RUNNING/SLEEPING/ZOMBIE 术语；
 *   ③ 轮转公平：sched_pick_next 从 next_slot 起环形扫描，N 个就绪实体轮流被选；
 *   ④ 时间片以 tick 为单位（tick=10Hz → SCHED_SLICE=10 即 1 秒）；到期只记统计
 *      与重置 slice，真正的硬抢占切换是后续（诚实边界，见报告）。
 */
#ifndef LOONGOS_SCHED_H
#define LOONGOS_SCHED_H

#ifndef LOONGOS_SCHED_TYPES
#define LOONGOS_SCHED_TYPES
typedef unsigned char  u8;
typedef unsigned short u16;
typedef unsigned int   u32;
typedef unsigned long  u64;
#endif

/* 进程调度状态（五态；S_FREE 表示槽位空闲，对齐 proc 的 P_FREE 语义） */
#define S_FREE      0u
#define S_RUNNABLE  1u
#define S_RUNNING   2u
#define S_SLEEPING  3u
#define S_ZOMBIE    4u

#define SCHED_NPROC   8u    /* 调度实体上限（与 proc.h 的 NPROC 对齐；66.0-mp 由 4 扩到 8） */
#define SCHED_SLICE   10u   /* 默认时间片（tick 数；10Hz → 1 秒） */

/* ---- 58.0-B 新增 syscall 号（紧接 58.0-A 的 22~25；proc.h/usys.h 的 SYS_max→28）---- */
#define SYS_yield      26   /* yield() -> 让出 CPU 到下一个就绪进程，返回新 pid / 0 */
#define SYS_schedstat  27   /* schedstat(struct uschedstat *) -> 0 / -1 */

/* 用户可见的调度快照（纯定长、无指针，布局确定；内核 schedstat 逐字段写入）。
 * 偏移：每个 ent 20B × SCHED_NPROC = 20*SCHED_NPROC，随后 current/ctx/expires/yields 各 4B。
 * 66.0-mp 扩到 8 槽：160B + 16B = 176B；内核侧按 SCHED_NPROC*5 动态计算，不再写死 20。 */
struct usched_ent {
    u32 pid;
    u32 state;
    u32 slice;
    u32 ticks_run;
    u32 switches;
};
struct uschedstat {
    struct usched_ent ent[SCHED_NPROC];   /* 80B */
    u32 current;                          /* 80 */
    u32 ctx_switches;                     /* 84 */
    u32 slice_expires;                    /* 88 */
    u32 yields;                           /* 92 */
};

/* 一个调度实体：pid + 状态 + 时间片 + 统计（与 proc 槽位按 pid 对齐，平行视图） */
struct sched_ent {
    u32 pid;
    u32 state;
    u32 slice;          /* 剩余时间片（tick） */
    u32 ticks_run;      /* 累计运行 tick */
    u32 switches;       /* 被切上 CPU 的次数 */
};

/* 调度器：固定实体表 + 轮转指针 + 全局统计 */
struct scheduler {
    struct sched_ent ent[SCHED_NPROC];
    u32 current;        /* 当前 RUNNING 的 pid；0 = 无 */
    u32 next_slot;      /* 轮转 pick 的起始槽（公平性核心） */
    u32 ctx_switches;   /* 累计上下文切换次数 */
    u32 slice_expires;  /* 累计时间片到期次数 */
    u32 yields;         /* 累计主动让出次数 */
};

/* ---- 纯逻辑 API（sched.c 实现，宿主可测）---- */
void sched_init(struct scheduler *s);
/* 新建实体 → RUNNABLE：返回槽号(0..N-1)，表满/重复 pid 返回 -1 */
int  sched_add(struct scheduler *s, u32 pid);
/* 移除实体（置 S_FREE）：成功 0，找不到 -1；若移的是 current 则 current 归 0 */
int  sched_remove(struct scheduler *s, u32 pid);
/* 状态迁移（非法迁移返回 -1）：S_FREE 只能经 sched_add/remove；S_ZOMBIE 只能 remove */
int  sched_set_state(struct scheduler *s, u32 pid, u32 st);
/* 按 pid 找实体，找不到返回 0 */
struct sched_ent *sched_find(struct scheduler *s, u32 pid);
/* 轮转挑选下一个 RUNNABLE 实体（从 next_slot 环形扫描）；不改其状态，返回 0 表示无 */
struct sched_ent *sched_pick_next(struct scheduler *s);
/* 推进一个 tick：当前 RUNNING 的 slice--、ticks_run++；到期则重置 slice 且计数，
 * 返回 1=时间片到期 / 0=未到期 / -1=无 RUNNING 实体 */
int  sched_tick(struct scheduler *s);
/* 主动让出：当前 RUNNING→RUNNABLE、统计 yields++，pick_next→RUNNING；
 * 返回切上的新 pid（0=无其他就绪实体，当前保持 RUNNING） */
u32  sched_yield(struct scheduler *s);

/* ---- 71.0-smp：每 CPU 独立运行队列 + 跨核迁移 / 负载均衡（纯逻辑，宿主可测）----
 * 设计取舍：
 *   ① 复用 struct scheduler 作为每核私有 runqueue（各有 ent/next_slot/current/统计），
 *      不改动 58.0-B~66.0-mp 的单核 API，CPU0 旧路径零扰动；
 *   ② 实体按 pid 唯一归属某一个核，sched_mq_* 负责查找/放置/迁移；
 *   ③ 负载均衡采用「最忙核 → 最闲核，差 >=2 才迁 RUNNABLE」的保守策略，
 *      不迁 RUNNING（避免跨核现场抢夺），因此不会与每核栈/异常帧冲突；
 *   ④ 无锁、无硬件依赖，实际内核调用点由 spin_lock 保护。
 */
#define SCHED_MAX_CPU   4u
#define SCHED_LB_IMBALANCE 2u   /* 负载差达到该阈值才触发均衡 */

struct sched_mq {
    u32 ncpu;                   /* 实际在线核数（1..SCHED_MAX_CPU） */
    struct scheduler rq[SCHED_MAX_CPU];
    u32 migrations;             /* 累计跨核迁移成功次数 */
    u32 balances;               /* 累计均衡扫描次数（含无需迁移） */
};

void sched_mq_init(struct sched_mq *mq, u32 ncpu);
/* 把 pid 放进指定核的 runqueue（RUNNABLE）；重复 pid / 越界 / 表满返回 -1 */
int  sched_mq_add(struct sched_mq *mq, u32 cpu, u32 pid);
/* 任意核移除 pid；成功 0，找不到 -1 */
int  sched_mq_remove(struct sched_mq *mq, u32 pid);
/* 状态迁移（不跨核） */
int  sched_mq_set_state(struct sched_mq *mq, u32 pid, u32 st);
/* 全队列按 pid 查实体 */
struct sched_ent *sched_mq_find(struct sched_mq *mq, u32 pid);
/* 返回 pid 所在核号；不存在返回 -1 */
int  sched_mq_cpu_of(struct sched_mq *mq, u32 pid);
/* 该核就绪实体数（RUNNABLE + RUNNING） */
u32  sched_mq_load(struct sched_mq *mq, u32 cpu);
/* 自动放到当前负载最轻的核（并列取编号最小）；返回落点核号，-1 失败 */
int  sched_mq_place(struct sched_mq *mq, u32 pid);
/* 把 pid 迁到 dst 核：仅允许 RUNNABLE（RUNNING 需先 yield 再迁），返回 0/-1 */
int  sched_mq_migrate(struct sched_mq *mq, u32 pid, u32 dst);
/* 一次保守负载均衡：最忙核的 RUNNABLE 迁一个到最闲核；返回 1=发生迁移 0=无需 */
int  sched_mq_balance(struct sched_mq *mq);
/* 以下四个均作用于单核 rq[cpu]，复用单核轮转语义 */
struct sched_ent *sched_mq_pick_next(struct sched_mq *mq, u32 cpu);
int  sched_mq_tick(struct sched_mq *mq, u32 cpu);
u32  sched_mq_yield(struct sched_mq *mq, u32 cpu);

#endif /* LOONGOS_SCHED_H */
