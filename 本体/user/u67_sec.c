/* 第六十七轮 67.0-sec —— 用户态身份与 syscall 鉴权验证程序
 * （-nostdlib EL0，经 b64 注入 /home 后 run，只编不内嵌，零扰动黄金基线）。
 *
 * 两种入口身份各跑一遍，输出 [R67] key=value 供 test_round67.py 独立核对：
 *   - root(0)  身份 run：读私密 /etc/shadow 成功 → setuid(1000) 降权 →
 *     降权后读私密被拒、setuid(0) 提权被拒、kill root 被拒、chown 被拒 →
 *     fork 子继承 uid=1000 且同样受约束 → wait 回收退出码；
 *   - demo(1000) 身份 run：全程读私密被拒、提权被拒、kill root 被拒，
 *     但可管理自己创建的文件、fork 子继承 1000。
 */
#include "user.h"

#define U67_PRIVATE 1u   /* FM_PRIVATE，与 fs.h 保持一致（用户态不引 fs.h） */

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
{ u_puts("[R67] "); u_puts(k); u_puts("="); pdec(v); pc('\n'); }

/* 私密文件读探测：open 成功则立即 close 并返回 1，否则返回 0 */
static long try_open_shadow(void)
{
    long fd = u_open("/etc/shadow");
    if (fd >= 0) { u_close(fd); return 1; }
    return 0;
}

/* 私密文件 stat 探测：成功 1 / 拒绝 0 */
static long try_stat_shadow(void)
{
    struct ustat st;
    return u_stat("/etc/shadow", &st) == 0 ? 1 : 0;
}

static void child_checks(void)
{
    long uid = u_getuid();
    kv("child_uid", uid);
    kv("child_euid", u_geteuid());
    kv("child_shadow", try_open_shadow());
    kv("child_escalate", u_setuid(0));
    kv("child_kill", u_kill(1, USIG_TERM));
    u_procexit(0);
}

int main(void)
{
    long start = u_getuid();
    kv("start_uid", start);
    kv("start_euid", u_geteuid());

    if (start == 0) {
        /* ---- root 视角：跨 uid 信号隔离（root 子 vs 降权后的父）---- */
        kv("shadow_root", try_open_shadow());
        kv("stat_shadow_root", try_stat_shadow());
        long rchild = u_fork();
        if (rchild == 0) u_procexit(0);
        if (rchild < 0) { kv("root_fork_fail", 1); sys_exit(1); }
        kv("kill_same_uid", u_kill(rchild, USIG_TERM));   /* root → root 子：0 */
        kv("drop_to_1000", u_setuid(1000));
        kv("uid_after_drop", u_getuid());
        kv("kill_other_uid", u_kill(rchild, USIG_TERM));  /* 1000 → root 子：-1 */
        int rst = -1;
        kv("root_child_ret", u_wait(&rst));
        kv("root_child_status", rst);
    } else {
        kv("shadow_demo", try_open_shadow());
        kv("escalate", u_setuid(0));
        kv("uid_after_escalate", u_getuid());
        kv("setuid_self", u_setuid(start));
    }

    /* ---- 降权/demo 后的共同鉴权判据 ---- */
    kv("shadow_low", try_open_shadow());
    kv("stat_shadow_low", try_stat_shadow());
    kv("escalate_back", u_setuid(0));
    kv("kill_root", u_kill(1, USIG_TERM));
    kv("chown_denied", u_chown("/home/readme.txt", 1001));

    /* 自己创建的文件：属主为当前 uid，可 chmod 私密位、可 stat
       （先清掉上一轮可能留下的同名文件，保证重复运行幂等） */
    u_unlink("/home/demo/u67own");
    kv("own_create", u_creat("/home/demo/u67own") == 0 ? 0 : -1);
    kv("own_chmod", u_chmod("/home/demo/u67own", U67_PRIVATE));
    struct ustat st;
    long rs = u_stat("/home/demo/u67own", &st);
    kv("own_stat", rs);
    kv("own_stat_mode", rs == 0 ? (long)st.mode : -1);
    kv("own_stat_uid", rs == 0 ? (long)st.uid : -1);

    /* fork 子进程继承身份，且不能提权 / 读私密 / 杀 root */
    long c = u_fork();
    if (c == 0) child_checks();
    if (c < 0) { kv("fork_fail", 1); sys_exit(1); }
    int status = -1;
    long w = u_wait(&status);
    kv("child_ret", w);
    kv("child_status", status);
    kv("final_uid", u_getuid());
    sys_exit(0);
}
