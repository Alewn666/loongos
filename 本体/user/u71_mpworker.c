/* 71.0-smp B2 —— 从核 EL0 真实多核用户态 worker
 *
 * 由内核 smp_el0_trampoline 直接 eret 进入 EL0，x0 = 本核 cpu 号（0..3），
 * SP_EL0 = 每核独立 4KB 栈。刻意不链 crt0.S / liblos.c：
 *   - 自定义 _start 把 x0 原样传给 main(cpu)，不碰全局堆/文件层等未加锁状态；
 *   - 只读自己那格按核数据槽（SMP_EL0_AREA + cpu*256），只写自己的 result 字段，
 *     零共享写冲突，因此无需给内核 fs/堆加跨核锁。
 *
 * 输入：slot[2..25] = cpu*1000 + i（内核预填）
 * 输出：slot[1] = FNV-1a 叠 16 轮的结果；随后 svc #0 (x8=1) 体面退出 EL0。
 * 验收：test_smp_el0.py 用相同算法在宿主独立算出各核期望值并逐核比对。
 */
typedef unsigned long u64;
typedef unsigned int  u32;

#define SMP_EL0_AREA  0x40380000UL
#define SMP_EL0_SLOT  256

__asm__(
    ".text\n"
    ".global _start\n"
    "_start:\n"
    "  bl main\n"                 /* x0 = cpu，原样作为 main 第一个参数 */
    "  mov x8, #1\n"              /* SYS_exit（理论不可达：main 内部已退出） */
    "  svc #0\n"
    "1: wfe\n"
    "  b 1b\n"
);

static void __attribute__((noreturn)) sys_exit(void)
{
    __asm__ volatile("mov x8, #1\n svc #0" ::: "x8", "memory");
    for (;;) { }
}

int main(u64 cpu)
{
    volatile u64 *slot = (volatile u64 *)(SMP_EL0_AREA + cpu * SMP_EL0_SLOT);
    u32 h = 2166136261u;
    for (int r = 0; r < 16; r++) {
        for (int i = 0; i < 24; i++) {
            h ^= (u32)(slot[2 + i] + (u64)r);
            h *= 16777619u;
        }
    }
    slot[1] = (u64)h;             /* 只写自己那格，无竞争 */
    sys_exit();
}
