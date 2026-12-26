/* test_inflate_host.c —— inflate.c 的宿主单测 / 差分工具（不链接进内核）
 *
 * 用法：
 *   cc -std=gnu11 -Wall -Werror -I. test_inflate_host.c inflate.c -o test_inflate_host
 *   ./test_inflate_host gzip    in.gz   out.bin [cap]
 *   ./test_inflate_host zlib    in.z    out.bin [cap]
 *   ./test_inflate_host deflate in.raw  out.bin [cap]
 * 退出码：0=成功 2=输出被截断(TRUNC, 已写 cap 字节) 1=数据错误 -1=参数错误
 * 实际回归放在 test_inflate.py（随机/边界/坏数据全量比对 Python zlib）。
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "inflate.h"

static unsigned char *slurp(const char *p, long *n)
{
    FILE *f = fopen(p, "rb");
    if (!f) return 0;
    fseek(f, 0, SEEK_END);
    long len = ftell(f);
    fseek(f, 0, SEEK_SET);
    if (len < 0) { fclose(f); return 0; }
    unsigned char *b = (unsigned char *)malloc((size_t)len + 1);
    if (!b) { fclose(f); return 0; }
    if (len > 0 && fread(b, 1, (size_t)len, f) != (size_t)len) { free(b); fclose(f); return 0; }
    fclose(f);
    *n = len;
    return b;
}

int main(int argc, char **argv)
{
    if (argc < 4) {
        fprintf(stderr, "usage: %s gzip|zlib|deflate in out [cap]\n", argv[0]);
        return -1;
    }
    long inlen = 0;
    unsigned char *in = slurp(argv[2], &inlen);
    if (!in) { fprintf(stderr, "read %s failed\n", argv[2]); return -1; }
    long cap = argc >= 5 ? strtol(argv[4], 0, 10) : 8L * 1024 * 1024;
    if (cap <= 0) cap = 8L * 1024 * 1024;
    unsigned char *out = (unsigned char *)malloc((size_t)cap + 1);
    if (!out) { free(in); return -1; }

    int r;
    if (!strcmp(argv[1], "gzip")) r = los_gzip_inflate(in, (int)inlen, out, (int)cap);
    else if (!strcmp(argv[1], "zlib")) r = los_zlib_inflate(in, (int)inlen, out, (int)cap);
    else if (!strcmp(argv[1], "deflate")) r = los_deflate_inflate(in, (int)inlen, out, (int)cap);
    else { fprintf(stderr, "bad mode\n"); free(in); free(out); return -1; }

    if (r >= 0 || r == LOS_INFLATE_TRUNC) {
        FILE *f = fopen(argv[3], "wb");
        if (!f) { free(in); free(out); return -1; }
        long wn = r >= 0 ? r : cap;
        if (wn > 0) fwrite(out, 1, (size_t)wn, f);
        fclose(f);
    }
    free(in);
    free(out);
    if (r == LOS_INFLATE_TRUNC) return 2;
    if (r < 0) return 1;
    return 0;
}
