/* crypto.c 宿主差分：确定性输入矩阵，打印每项 hex 结果供 C 基线 vs Rust 逐字节比较 */
#include <stdio.h>
#include <string.h>
#include "crypto.h"

int main(void)
{
    u8 data[300];
    for (int i = 0; i < (int)sizeof data; i++) data[i] = (u8)(i * 73 + 19);
    char hex[400];
    for (int len = 0; len <= 260; len++) {
        u8 h[32];
        sha256(len ? data : (const u8 *)"", (u32)len, h);
        to_hex(h, 32, hex);
        printf("sha256 %d %s\n", len, hex);
    }
    const char *pws[] = { "", "a", "loong2026", "correct horse battery staple",
                          "0123456789012345678901234567890123456789012345678901234567890123",
                          "01234567890123456789012345678901234567890123456789012345678901234" };
    const int slens[] = { 0, 1, 4, 8, 23, 24, 32, 64, 65, 100 };
    for (int p = 0; p < 7; p++)
        for (int s = 0; s < 10; s++)
            for (int it = 1; it <= 7; it++) {
                u8 h[32];
                sha256_iter(data, (u32)slens[s], pws[p], (u32)it, h);
                to_hex(h, 32, hex);
                printf("iter %d %d %d %s\n", p, slens[s], it, hex);
            }
    u8 a[20]; for (int i = 0; i < 20; i++) a[i] = (u8)(i * 11 + 3);
    for (int pos = -1; pos < 20; pos++) {
        u8 b[20]; memcpy(b, a, 20);
        if (pos >= 0) b[pos] ^= 0x40;
        printf("ct %d %d\n", pos, ct_memeq(a, b, 20));
    }
    printf("hw %d\n", sha256_hw_enabled());
    return 0;
}
