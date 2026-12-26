/* inflate.h —— 纯逻辑 DEFLATE / gzip / zlib 解压（RFC 1951 / 1952，无 libc 依赖）
 *
 * 用途：浏览器解码 Content-Encoding: gzip|deflate 的响应体。
 * 方式：整段输入 → 整段输出（输出缓冲由调用方提供），不分配内存、不依赖 stdio；
 *       同一份代码既可在裸机内核编译，也可在宿主机做逐字节单测。
 *
 * 返回值：
 *   >= 0 : 解压后的字节数
 *   LOS_INFLATE_ERR  (-1) : 数据损坏 / 不支持的流（gzip 还包含 CRC32/ISIZE 不匹配）
 *   LOS_INFLATE_TRUNC(-2) : 输出超过 dstcap，已尽量写满 dstcap 字节（调用方可截断使用）
 *   LOS_INFLATE_BADARG(-3): 参数非法（空指针或负长度）
 */
#ifndef LOONGOS_INFLATE_H
#define LOONGOS_INFLATE_H

#define LOS_INFLATE_ERR     (-1)
#define LOS_INFLATE_TRUNC   (-2)
#define LOS_INFLATE_BADARG  (-3)

int los_gzip_inflate(const unsigned char *src, int srclen, unsigned char *dst, int dstcap);
int los_zlib_inflate(const unsigned char *src, int srclen, unsigned char *dst, int dstcap);
int los_deflate_inflate(const unsigned char *src, int srclen, unsigned char *dst, int dstcap);

#endif
