/* 68.0-elf —— LoongOS 用户态 C 工具链端到端示范程序
 * 由 tools/los-gcc 一键编译（crt0.S + liblos.c），验证：
 *   los_printf 格式化、静态堆 malloc/calloc/realloc/free、字符串工具、
 *   POSIX 文件读、argc/argv 参数区、fork/wait 子进程与 uid 继承。
 * 输出 [R68] key=value 供 test_round68.py 独立核对。
 */
#include "loslib.h"

static void kv(const char *k, long v)
{
    los_printf("[R68] %s=%d\n", k, (int)v);
}

int main(void)
{
    kv("argc", u_argc());
    kv("uid", los_getuid());
    los_printf("[R68] fmt=%s:%d:%u:%x:%c:%%\n", "ok", -42, 42u, 0x1au, 'Z');
    kv("fmt_ok", 1);

    /* 堆：首次适应 + 拆分 + 合并 + realloc 保数据 */
    char *a = (char *)los_malloc(64);
    char *b = (char *)los_calloc(4, 16);
    int heap_ok = (a && b) ? 1 : 0;
    if (heap_ok) {
        los_strcpy(a, "hello-los");
        los_memset(b, 0, 64);
        heap_ok &= (los_strcmp(a, "hello-los") == 0 && b[0] == 0 && b[63] == 0);
        char *c = (char *)los_realloc(a, 128);
        heap_ok &= (c && los_strcmp(c, "hello-los") == 0);
        los_free(c);
        los_free(b);
        char *d = (char *)los_malloc(80);   /* 复用合并后的空闲块 */
        heap_ok &= (d != 0);
        los_free(d);
    }
    kv("heap_ok", heap_ok);
    kv("atoi", (int)los_atoi("-123"));

    char s[32];
    los_strcpy(s, "LoongOS");
    los_memcpy(s + 7, "-elf", 5);   /* 覆盖 "LoongOS" 的结尾 NUL */
    kv("str_ok", los_strcmp(s, "LoongOS-elf") == 0);

    long fd = los_open("/home/readme.txt");
    char buf[128];
    long n = (fd >= 0) ? los_read(fd, buf, sizeof(buf)) : -1;
    kv("file_read", n);
    if (fd >= 0) los_close(fd);

    long c = los_fork();
    if (c == 0) {
        kv("child_uid", los_getuid());
        u_procexit(0);
    }
    if (c < 0) { kv("fork_fail", 1); return 1; }
    int st = -1;
    long w = los_wait(&st);
    kv("child_ret", w);
    kv("child_status", st);
    kv("done", 1);
    return 0;
}
