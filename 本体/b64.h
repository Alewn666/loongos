/* b64.h —— 纯函数 base64 编解码（无状态，可宿主单测，与 path.h 同一定位）
 *
 * 为什么存在（第三十七轮，批次 2「文件进出通道」）：
 *   LoongOS 已有 cat/write/cp 读写任意字节文件，但文件「进出系统」缺最后一环：
 *   外部文件（图片/文本/小脚本）无法进系统，系统内的文件也无法导出。
 *   没有 U 盘驱动（USB 只做 HID 键鼠）、没有应用层文件传输协议（TCP 只有协议栈），
 *   最稳妥的通用通道是把二进制文件编成 base64 纯文本，经串口 / 图形终端粘贴进出。
 *
 *   b64out <路径>  → 读文件，按 76 字符折行打印 base64（复制即可带走）
 *   b64in  <路径>  → 粘贴 base64 文本（每行<=76 字符，空行或 '.' 结束），解码写回文件
 *
 * 类型：用 unsigned char，不依赖内核 u8 别名；freestanding 与宿主 gcc 均可编译。
 * 不引入堆、不依赖任何内核符号，便于宿主单测 1:1 覆盖真代码。
 */
#ifndef LOONGOS_B64_H
#define LOONGOS_B64_H

static const char b64_alphabet[] =
    "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";

/* 编码 in[0..len) → out（out 需 >= (len+2)/3*4 + 1 字节）。返回写出长度（不含 NUL）。
   不添加换行；长度非 3 倍数时尾部补 '='。 */
/* 编码 in[0..len) → out（out 需 >= (len+2)/3*4 + 1 字节）。返回写出长度（不含 NUL）。 */
int b64_encode(const unsigned char *in, int len, char *out);
/* 单字符 → 0..63；-1 表示非字母（含 '=' 与空白）。 */
int b64_val(char c);
/* 解码 in → out（out 可写 cap 字节）。忽略空白与 '='；非法/容量不足返回 -1。 */
int b64_decode(const char *in, unsigned char *out, int cap);

#endif /* LOONGOS_B64_H */
