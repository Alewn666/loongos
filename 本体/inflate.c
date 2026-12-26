/* inflate.c —— 纯逻辑 DEFLATE / gzip / zlib 解压（RFC 1951 / 1952）
 *
 * 实现取自 zlib 的公开算法（puff 风格的规范 Huffman 解码 + 长度/距离表），
 * 重写为无 libc、无分配、固定小栈的实现；CRC32 用标准查表（0xEDB88320）。
 * 不处理多 part 的 zip、不处理预置字典（FDICT → ERR）。
 */
#include "inflate.h"

#define INF_MAXBITS 15

struct huff {
    short count[INF_MAXBITS + 1];
    short symbol[288];
};

struct inf {
    const unsigned char *in;
    int inlen, incnt;
    unsigned int bitbuf;
    int bitcnt;
    unsigned char *out;
    int outcap, outlen;
    int truncated;
};

/* ---------- 位读取（LSB 优先） ---------- */
static int inf_bits(struct inf *s, int need)
{
    while (s->bitcnt < need) {
        if (s->incnt >= s->inlen) return -1;
        s->bitbuf |= (unsigned int)s->in[s->incnt++] << s->bitcnt;
        s->bitcnt += 8;
    }
    if (need == 0) return 0;
    int v = (int)(s->bitbuf & ((1u << need) - 1u));
    s->bitbuf >>= need;
    s->bitcnt -= need;
    return v;
}

/* ---------- 规范 Huffman：按码长构表、逐位解码（puff 同款） ---------- */
static int huff_build(struct huff *h, const unsigned char *lens, int n)
{
    int offs[INF_MAXBITS + 1];
    for (int i = 0; i <= INF_MAXBITS; i++) h->count[i] = 0;
    for (int i = 0; i < n; i++) {
        if (lens[i] > INF_MAXBITS) return -1;
        h->count[lens[i]]++;
    }
    if (h->count[0] == n) return 0;            /* 空树：允许（不用于编码） */
    int left = 1;
    for (int len = 1; len <= INF_MAXBITS; len++) {
        left <<= 1;
        left -= h->count[len];
        if (left < 0) return -1;               /* 超订 */
    }
    offs[1] = 0;
    for (int len = 1; len < INF_MAXBITS; len++) offs[len + 1] = offs[len] + h->count[len];
    for (int i = 0; i < n; i++)
        if (lens[i]) h->symbol[offs[lens[i]]++] = (short)i;
    return 0;
}

static int huff_dec(struct inf *s, const struct huff *h)
{
    int code = 0, first = 0, index = 0;
    for (int len = 1; len <= INF_MAXBITS; len++) {
        if (s->bitcnt < 1) {
            if (s->incnt >= s->inlen) return -1;
            s->bitbuf |= (unsigned int)s->in[s->incnt++] << s->bitcnt;
            s->bitcnt += 8;
        }
        code |= (int)(s->bitbuf & 1u);
        s->bitbuf >>= 1;
        s->bitcnt--;
        int count = h->count[len];
        if (code - count < first) return h->symbol[index + (code - first)];
        index += count;
        first += count;
        first <<= 1;
        code <<= 1;
    }
    return -1;
}

/* ---------- 区块解码 ---------- */
static const unsigned short inf_lbase[29] = {
    3,4,5,6,7,8,9,10,11,13,15,17,19,23,27,31,35,43,51,59,67,83,99,115,131,163,195,227,258
};
static const unsigned char inf_lext[29] = {
    0,0,0,0,0,0,0,0,1,1,1,1,2,2,2,2,3,3,3,3,4,4,4,4,5,5,5,5,0
};
static const unsigned short inf_dbase[30] = {
    1,2,3,4,5,7,9,13,17,25,33,49,65,97,129,193,257,385,513,769,
    1025,1537,2049,3073,4097,6145,8193,12289,16385,24577
};
static const unsigned char inf_dext[30] = {
    0,0,0,0,1,1,2,2,3,3,4,4,5,5,6,6,7,7,8,8,9,9,10,10,11,11,12,12,13,13
};

static int inf_codes(struct inf *s, const struct huff *lit, const struct huff *dst)
{
    for (;;) {
        int sym = huff_dec(s, lit);
        if (sym < 0) return -1;
        if (sym < 256) {
            if (s->outlen >= s->outcap) { s->truncated = 1; return 0; }
            s->out[s->outlen++] = (unsigned char)sym;
        } else if (sym == 256) {
            return 0;
        } else {
            int si = sym - 257;
            if (si >= 29) return -1;
            int e = inf_bits(s, inf_lext[si]);
            if (e < 0) return -1;
            int len = inf_lbase[si] + e;
            int di = huff_dec(s, dst);
            if (di < 0 || di >= 30) return -1;
            int de = inf_bits(s, inf_dext[di]);
            if (de < 0) return -1;
            int dist = inf_dbase[di] + de;
            if (dist > s->outlen) return -1;
            while (len-- > 0) {
                if (s->outlen >= s->outcap) { s->truncated = 1; return 0; }
                s->out[s->outlen] = s->out[s->outlen - dist];
                s->outlen++;
            }
        }
    }
}

static int inf_stored(struct inf *s)
{
    s->bitbuf = 0;
    s->bitcnt = 0;
    if (s->incnt + 4 > s->inlen) return -1;
    int len = (int)s->in[s->incnt] | ((int)s->in[s->incnt + 1] << 8);
    int nlen = (int)s->in[s->incnt + 2] | ((int)s->in[s->incnt + 3] << 8);
    s->incnt += 4;
    if ((len ^ 0xffff) != nlen) return -1;
    if (s->incnt + len > s->inlen) return -1;
    for (int i = 0; i < len; i++) {
        if (s->outlen >= s->outcap) { s->truncated = 1; return 0; }
        s->out[s->outlen++] = s->in[s->incnt++];
    }
    return 0;
}

static int inf_fixed(struct inf *s)
{
    unsigned char lens[288 + 32];
    struct huff lit, dst;
    int i = 0;
    for (; i < 144; i++) lens[i] = 8;
    for (; i < 256; i++) lens[i] = 9;
    for (; i < 280; i++) lens[i] = 7;
    for (; i < 288; i++) lens[i] = 8;
    for (; i < 288 + 30; i++) lens[i] = 5;
    lens[288 + 30] = 0; lens[288 + 31] = 0;
    if (huff_build(&lit, lens, 288) != 0) return -1;
    if (huff_build(&dst, lens + 288, 30) != 0) return -1;
    return inf_codes(s, &lit, &dst);
}

static int inf_dynamic(struct inf *s)
{
    static const unsigned char ord[19] = {
        16,17,18,0,8,7,9,6,10,5,11,4,12,3,13,2,14,1,15
    };
    unsigned char lens[286 + 30];
    unsigned char clens[19];
    struct huff cl, lit, dst;
    int nlen = inf_bits(s, 5), ndist = inf_bits(s, 5), ncode = inf_bits(s, 4);
    if (nlen < 0 || ndist < 0 || ncode < 0) return -1;
    nlen += 257;
    ndist += 1;
    ncode += 4;
    if (nlen > 286 || ndist > 30) return -1;
    for (int i = 0; i < 19; i++) clens[i] = 0;
    for (int i = 0; i < ncode; i++) {
        int v = inf_bits(s, 3);
        if (v < 0) return -1;
        clens[ord[i]] = (unsigned char)v;
    }
    if (huff_build(&cl, clens, 19) != 0) return -1;
    int total = nlen + ndist, i = 0;
    while (i < total) {
        int sym = huff_dec(s, &cl);
        if (sym < 0) return -1;
        if (sym < 16) {
            lens[i++] = (unsigned char)sym;
        } else {
            int len = 0, rep;
            if (sym == 16) {
                if (i == 0) return -1;
                len = lens[i - 1];
                rep = inf_bits(s, 2);
                if (rep < 0) return -1;
                rep += 3;
            } else if (sym == 17) {
                rep = inf_bits(s, 3);
                if (rep < 0) return -1;
                rep += 3;
            } else {
                rep = inf_bits(s, 7);
                if (rep < 0) return -1;
                rep += 11;
            }
            if (i + rep > total) return -1;
            while (rep-- > 0) lens[i++] = (unsigned char)len;
        }
    }
    if (huff_build(&lit, lens, nlen) != 0) return -1;
    if (huff_build(&dst, lens + nlen, ndist) != 0) return -1;
    return inf_codes(s, &lit, &dst);
}

/* 解压一个 raw DEFLATE 流；*used = 消耗的输入字节数；返回输出字节数或负值 */
static int inf_run(const unsigned char *src, int srclen, unsigned char *dst, int dstcap, int *used)
{
    struct inf s;
    s.in = src; s.inlen = srclen; s.incnt = 0;
    s.bitbuf = 0; s.bitcnt = 0;
    s.out = dst; s.outcap = dstcap; s.outlen = 0;
    s.truncated = 0;
    if (dstcap < 0) return LOS_INFLATE_ERR;
    int final = 0;
    while (!final) {
        final = inf_bits(&s, 1);
        if (final < 0) return LOS_INFLATE_ERR;
        int type = inf_bits(&s, 2);
        if (type < 0) return LOS_INFLATE_ERR;
        int r;
        if (type == 0) r = inf_stored(&s);
        else if (type == 1) r = inf_fixed(&s);
        else if (type == 2) r = inf_dynamic(&s);
        else return LOS_INFLATE_ERR;
        if (r != 0) return LOS_INFLATE_ERR;
        if (s.truncated) {
            if (used) *used = s.incnt;
            return LOS_INFLATE_TRUNC;
        }
    }
    if (used) *used = s.incnt;
    return s.outlen;
}

/* ---------- CRC32（gzip 尾校验） ---------- */
static const unsigned int inf_crc_tab[256] = {
    0x00000000u, 0x77073096u, 0xEE0E612Cu, 0x990951BAu, 0x076DC419u, 0x706AF48Fu, 0xE963A535u, 0x9E6495A3u,
    0x0EDB8832u, 0x79DCB8A4u, 0xE0D5E91Eu, 0x97D2D988u, 0x09B64C2Bu, 0x7EB17CBDu, 0xE7B82D07u, 0x90BF1D91u,
    0x1DB71064u, 0x6AB020F2u, 0xF3B97148u, 0x84BE41DEu, 0x1ADAD47Du, 0x6DDDE4EBu, 0xF4D4B551u, 0x83D385C7u,
    0x136C9856u, 0x646BA8C0u, 0xFD62F97Au, 0x8A65C9ECu, 0x14015C4Fu, 0x63066CD9u, 0xFA0F3D63u, 0x8D080DF5u,
    0x3B6E20C8u, 0x4C69105Eu, 0xD56041E4u, 0xA2677172u, 0x3C03E4D1u, 0x4B04D447u, 0xD20D85FDu, 0xA50AB56Bu,
    0x35B5A8FAu, 0x42B2986Cu, 0xDBBBC9D6u, 0xACBCF940u, 0x32D86CE3u, 0x45DF5C75u, 0xDCD60DCFu, 0xABD13D59u,
    0x26D930ACu, 0x51DE003Au, 0xC8D75180u, 0xBFD06116u, 0x21B4F4B5u, 0x56B3C423u, 0xCFBA9599u, 0xB8BDA50Fu,
    0x2802B89Eu, 0x5F058808u, 0xC60CD9B2u, 0xB10BE924u, 0x2F6F7C87u, 0x58684C11u, 0xC1611DABu, 0xB6662D3Du,
    0x76DC4190u, 0x01DB7106u, 0x98D220BCu, 0xEFD5102Au, 0x71B18589u, 0x06B6B51Fu, 0x9FBFE4A5u, 0xE8B8D433u,
    0x7807C9A2u, 0x0F00F934u, 0x9609A88Eu, 0xE10E9818u, 0x7F6A0DBBu, 0x086D3D2Du, 0x91646C97u, 0xE6635C01u,
    0x6B6B51F4u, 0x1C6C6162u, 0x856530D8u, 0xF262004Eu, 0x6C0695EDu, 0x1B01A57Bu, 0x8208F4C1u, 0xF50FC457u,
    0x65B0D9C6u, 0x12B7E950u, 0x8BBEB8EAu, 0xFCB9887Cu, 0x62DD1DDFu, 0x15DA2D49u, 0x8CD37CF3u, 0xFBD44C65u,
    0x4DB26158u, 0x3AB551CEu, 0xA3BC0074u, 0xD4BB30E2u, 0x4ADFA541u, 0x3DD895D7u, 0xA4D1C46Du, 0xD3D6F4FBu,
    0x4369E96Au, 0x346ED9FCu, 0xAD678846u, 0xDA60B8D0u, 0x44042D73u, 0x33031DE5u, 0xAA0A4C5Fu, 0xDD0D7CC9u,
    0x5005713Cu, 0x270241AAu, 0xBE0B1010u, 0xC90C2086u, 0x5768B525u, 0x206F85B3u, 0xB966D409u, 0xCE61E49Fu,
    0x5EDEF90Eu, 0x29D9C998u, 0xB0D09822u, 0xC7D7A8B4u, 0x59B33D17u, 0x2EB40D81u, 0xB7BD5C3Bu, 0xC0BA6CADu,
    0xEDB88320u, 0x9ABFB3B6u, 0x03B6E20Cu, 0x74B1D29Au, 0xEAD54739u, 0x9DD277AFu, 0x04DB2615u, 0x73DC1683u,
    0xE3630B12u, 0x94643B84u, 0x0D6D6A3Eu, 0x7A6A5AA8u, 0xE40ECF0Bu, 0x9309FF9Du, 0x0A00AE27u, 0x7D079EB1u,
    0xF00F9344u, 0x8708A3D2u, 0x1E01F268u, 0x6906C2FEu, 0xF762575Du, 0x806567CBu, 0x196C3671u, 0x6E6B06E7u,
    0xFED41B76u, 0x89D32BE0u, 0x10DA7A5Au, 0x67DD4ACCu, 0xF9B9DF6Fu, 0x8EBEEFF9u, 0x17B7BE43u, 0x60B08ED5u,
    0xD6D6A3E8u, 0xA1D1937Eu, 0x38D8C2C4u, 0x4FDFF252u, 0xD1BB67F1u, 0xA6BC5767u, 0x3FB506DDu, 0x48B2364Bu,
    0xD80D2BDAu, 0xAF0A1B4Cu, 0x36034AF6u, 0x41047A60u, 0xDF60EFC3u, 0xA867DF55u, 0x316E8EEFu, 0x4669BE79u,
    0xCB61B38Cu, 0xBC66831Au, 0x256FD2A0u, 0x5268E236u, 0xCC0C7795u, 0xBB0B4703u, 0x220216B9u, 0x5505262Fu,
    0xC5BA3BBEu, 0xB2BD0B28u, 0x2BB45A92u, 0x5CB36A04u, 0xC2D7FFA7u, 0xB5D0CF31u, 0x2CD99E8Bu, 0x5BDEAE1Du,
    0x9B64C2B0u, 0xEC63F226u, 0x756AA39Cu, 0x026D930Au, 0x9C0906A9u, 0xEB0E363Fu, 0x72076785u, 0x05005713u,
    0x95BF4A82u, 0xE2B87A14u, 0x7BB12BAEu, 0x0CB61B38u, 0x92D28E9Bu, 0xE5D5BE0Du, 0x7CDCEFB7u, 0x0BDBDF21u,
    0x86D3D2D4u, 0xF1D4E242u, 0x68DDB3F8u, 0x1FDA836Eu, 0x81BE16CDu, 0xF6B9265Bu, 0x6FB077E1u, 0x18B74777u,
    0x88085AE6u, 0xFF0F6A70u, 0x66063BCAu, 0x11010B5Cu, 0x8F659EFFu, 0xF862AE69u, 0x616BFFD3u, 0x166CCF45u,
    0xA00AE278u, 0xD70DD2EEu, 0x4E048354u, 0x3903B3C2u, 0xA7672661u, 0xD06016F7u, 0x4969474Du, 0x3E6E77DBu,
    0xAED16A4Au, 0xD9D65ADCu, 0x40DF0B66u, 0x37D83BF0u, 0xA9BCAE53u, 0xDEBB9EC5u, 0x47B2CF7Fu, 0x30B5FFE9u,
    0xBDBDF21Cu, 0xCABAC28Au, 0x53B39330u, 0x24B4A3A6u, 0xBAD03605u, 0xCDD70693u, 0x54DE5729u, 0x23D967BFu,
    0xB3667A2Eu, 0xC4614AB8u, 0x5D681B02u, 0x2A6F2B94u, 0xB40BBE37u, 0xC30C8EA1u, 0x5A05DF1Bu, 0x2D02EF8Du,
};

static unsigned int inf_crc32(const unsigned char *p, int n)
{
    unsigned int c = 0xFFFFFFFFu;
    for (int i = 0; i < n; i++) c = inf_crc_tab[(c ^ p[i]) & 0xFFu] ^ (c >> 8);
    return c ^ 0xFFFFFFFFu;
}

static unsigned int inf_u32le(const unsigned char *p)
{
    return (unsigned int)p[0] | ((unsigned int)p[1] << 8) |
           ((unsigned int)p[2] << 16) | ((unsigned int)p[3] << 24);
}

/* ---------- 对外接口 ---------- */
int los_deflate_inflate(const unsigned char *src, int srclen, unsigned char *dst, int dstcap)
{
    if (!src || !dst || srclen < 0 || dstcap < 0) return LOS_INFLATE_BADARG;
    return inf_run(src, srclen, dst, dstcap, 0);
}

int los_zlib_inflate(const unsigned char *src, int srclen, unsigned char *dst, int dstcap)
{
    if (!src || !dst || srclen < 0 || dstcap < 0) return LOS_INFLATE_BADARG;
    if (srclen < 6) return LOS_INFLATE_ERR;
    int cmf = src[0], flg = src[1];
    if ((cmf & 0x0f) != 8) return LOS_INFLATE_ERR;
    if (((cmf << 8) | flg) % 31 != 0) return LOS_INFLATE_ERR;
    if (flg & 0x20) return LOS_INFLATE_ERR;      /* FDICT：不支持预置字典 */
    return inf_run(src + 2, srclen - 2, dst, dstcap, 0);
}

int los_gzip_inflate(const unsigned char *src, int srclen, unsigned char *dst, int dstcap)
{
    if (!src || !dst || srclen < 0 || dstcap < 0) return LOS_INFLATE_BADARG;
    int off = 0, outtot = 0, members = 0;
    while (off + 18 <= srclen) {
        if (src[off] != 0x1f || src[off + 1] != 0x8b || src[off + 2] != 8) {
            if (members == 0) return LOS_INFLATE_ERR;
            break;                               /* 尾随垃圾：忽略 */
        }
        int flg = src[off + 3];
        if (flg & 0xE0) return LOS_INFLATE_ERR;
        off += 10;
        if (flg & 4) {
            if (off + 2 > srclen) return LOS_INFLATE_ERR;
            int xl = (int)src[off] | ((int)src[off + 1] << 8);
            off += 2 + xl;
            if (off > srclen) return LOS_INFLATE_ERR;
        }
        if (flg & 8) {
            while (off < srclen && src[off] != 0) off++;
            off++;
            if (off > srclen) return LOS_INFLATE_ERR;
        }
        if (flg & 16) {
            while (off < srclen && src[off] != 0) off++;
            off++;
            if (off > srclen) return LOS_INFLATE_ERR;
        }
        if (flg & 2) {
            off += 2;
            if (off > srclen) return LOS_INFLATE_ERR;
        }
        int used = 0;
        int r = inf_run(src + off, srclen - off, dst + outtot, dstcap - outtot, &used);
        if (r == LOS_INFLATE_TRUNC) return LOS_INFLATE_TRUNC;
        if (r < 0) return LOS_INFLATE_ERR;
        off += used;
        if (off + 8 > srclen) return LOS_INFLATE_ERR;
        unsigned int crc = inf_u32le(src + off);
        unsigned int isz = inf_u32le(src + off + 4);
        off += 8;
        if (inf_crc32(dst + outtot, r) != crc) return LOS_INFLATE_ERR;
        if (isz != (unsigned int)r) return LOS_INFLATE_ERR;
        outtot += r;
        members++;
    }
    if (members == 0) return LOS_INFLATE_ERR;
    return outtot;
}
