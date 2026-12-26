/* b64.c —— 原 b64.h 内联实现的 C 对照基线 */
#include "b64.h"

int b64_encode(const unsigned char *in, int len, char *out)
{
    int o = 0;
    for (int i = 0; i < len; i += 3) {
        unsigned v = (unsigned)in[i] << 16;
        if (i + 1 < len) v |= (unsigned)in[i + 1] << 8;
        if (i + 2 < len) v |= (unsigned)in[i + 2];
        int rem = len - i;
        out[o++] = b64_alphabet[(v >> 18) & 63];
        out[o++] = b64_alphabet[(v >> 12) & 63];
        if (rem >= 2) out[o++] = b64_alphabet[(v >> 6) & 63];
        if (rem >= 3) out[o++] = b64_alphabet[v & 63];
    }
    int pads = (3 - (len % 3)) % 3;
    for (int i = 0; i < pads; i++) out[o++] = '=';
    out[o] = 0;
    return o;
}

/* 单字符 → 0..63；'-1' 表示非字母（含 '=' 与空白）。 */
int b64_val(char c)
{
    if (c >= 'A' && c <= 'Z') return c - 'A';
    if (c >= 'a' && c <= 'z') return c - 'a' + 26;
    if (c >= '0' && c <= '9') return c - '0' + 52;
    if (c == '+') return 62;
    if (c == '/') return 63;
    return -1;
}

/* 解码 in → out（out 可写 cap 字节）。忽略空白与 '='；
   遇非法字符、输出容量不足或参数非法一律返回 -1，**且绝不越界写**。
   返回解码字节数（>=0）。不足一字节的余位自动丢弃。
   cap 是第三十七轮补上的：内核态调用方（b64in）把解码结果写进固定静态缓冲，
   没有 cap 就是 H1/H2/H3 同款「无边界写」，批次 1 刚修完不能在这里再引入。 */
int b64_decode(const char *in, unsigned char *out, int cap)
{
    if (!in || !out || cap < 0) return -1;
    int o = 0;
    unsigned acc = 0; int bits = 0;
    for (const char *p = in; *p; p++) {
        char c = *p;
        if (c == ' ' || c == '\t' || c == '\r' || c == '\n') continue;
        if (c == '=') continue;
        int v = b64_val(c);
        if (v < 0) return -1;
        acc = (acc << 6) | (unsigned)v;
        bits += 6;
        if (bits >= 8) {
            bits -= 8;
            if (o >= cap) return -1;   /* 写之前检查：宁可失败也不踩出缓冲 */
            out[o++] = (unsigned char)((acc >> bits) & 0xFF);
        }
    }
    return o;
}

