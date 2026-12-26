/* ============================================================================
 * browser.c —— LoongOS Safari 浏览器内核（HTTP + 轻量 HTML + 本地文件/目录 + 下载）
 * ----------------------------------------------------------------------------
 * 「可用水准」的边界（诚实说明）：
 *   - 支持 http:// 与 https://host[:port]/path（TLS 1.2 + X.509 证书链验证，
 *     DNS A 记录、HTTP/1.0 GET、2xx 响应、301/302/303/307/308 重定向最多 4 跳、
 *     Content-Type 判定）、file:// 与 /path 本地文件/目录；不支持 JS / CSS / Cookie。
 *   - HTML 只解析正文：标题、段落、换行、标题 h1..h3、列表 li、超链接 a[href]、
 *     img[alt]、注释与 script/style/head 跳过；UTF-8 中文原样走点阵字库。
 *   - 链接是一行一个的可点区域（命中后由 macdesktop.c 压历史并重新导航），
 *     相对链接按当前页面 base 解析；HTTP 页面里的本地路径按当前 host 解析。
 *   - 单页上限 64KB，动态 kmalloc，不占内核 BSS；g_safari_buf 仍保留 4096B
 *     供既有桌面测试符号读取。
 *   - 下载：流式写盘（fs_append）到 /home/downloads，自动命名/去重/按
 *     Content-Type 补扩展名，单文件上限 512KB（内存盘共 1MB）；
 *     二进制资源直接打开为「下载提示页」，链接点击命中已知二进制扩展名时
 *     由 macdesktop 走下载而不是导航。
 * ==========================================================================*/
#include "loongos.h"
#include "mm.h"
#include "gfx_draw.h"
#include "browser.h"
#include "fs.h"
#include "vfs.h"
#include "path.h"
#include "tls_api.h"
#include "inflate.h"

/* ---- 对外状态（g_safari_buf / g_safari_len 兼容旧桌面测试符号） ---- */
char g_safari_buf[BR_BUF_MAX];
int  g_safari_len;
char g_browser_url[BR_URL_MAX];
char g_browser_title[BR_TITLE_MAX];
char g_browser_content_type[48];
int  g_browser_http_status;
int  g_browser_err;
int  g_browser_mode;
int  g_browser_loading;
int  g_browser_binary;

char g_browser_dl_path[160];
int  g_browser_dl_size;
int  g_browser_dl_status;
int  g_browser_dl_err;

/* 最近一次 HTTP 取回的分阶段诊断（仅观察，不参与决策） */
int  g_http_dbg_stage;      /* 100=DNS失败 101=连接失败 102=无收包 103=头无效
                               104=重定向异常 105=非2xx 106=明确超限
                               107=dechunk失败 108=解压失败 109=成功 */
int  g_http_dbg_total;      /* 含响应头的原始收包字节数 */
int  g_http_dbg_off;        /* 响应头结束偏移 */
int  g_http_dbg_blen;       /* 去头后 body 字节数（dechunk 前） */
int  g_http_dbg_dechunk;    /* b_dechunk 返回值 */
int  g_http_dbg_dr;         /* b_decompress 返回值 */
int  g_http_dbg_ilen;       /* 压缩输入长度 */
int  g_http_dbg_dlen;       /* 解压输出长度 */
int  g_http_dbg_idle;       /* 收包循环最终连续空闲次数 */
int  g_http_dbg_tries;      /* 收包循环实际迭代次数 */

/* ---- 排版结果（kmalloc 动态分配） ---- */
struct br_line {
    char text[BR_LINE_CHARS];
    int  link;                 /* -1 或 g_links 下标 */
    int  heading;              /* 1=标题用蓝色加粗感 */
};
struct br_link {
    char url[BR_URL_MAX];
    int  line;
};
static struct br_line *g_lines;
static struct br_link *g_links;
static int g_lines_n, g_links_n;
static int g_scroll;
static int g_view_rows = 8;    /* 当前正文区可见行数（绘制时按窗口高度更新） */

struct br_url {
    int  http;                 /* 1=网络 URL（http 或 https） */
    int  https;                /* 1=TLS 加密，默认端口 443 */
    char host[96];
    int  port;
    char path[128];
};

/* ---- 无 libc 小工具 ---- */
static int b_streq(const char *a, const char *b)
{
    while (*a && *b) { if (*a != *b) return 0; a++; b++; }
    return *a == *b;
}
static int b_start(const char *s, const char *p)
{
    while (*p) { if (*s != *p) return 0; s++; p++; }
    return 1;
}
static int b_starti(const char *s, const char *p)
{
    while (*p) {
        char a = *s, b = *p;
        if (a >= 'A' && a <= 'Z') a = (char)(a + 32);
        if (b >= 'A' && b <= 'Z') b = (char)(b + 32);
        if (a != b) return 0;
        s++; p++;
    }
    return 1;
}
static int b_copy(char *d, int cap, const char *s)
{
    int n = 0;
    if (cap <= 0) return -1;
    while (s[n] && n < cap - 1) { d[n] = s[n]; n++; }
    d[n] = 0;
    return s[n] ? -1 : n;
}
static void b_zero(void *p, int n)
{
    volatile u8 *b = (volatile u8 *)p;
    while (n--) *b++ = 0;
}

/* ---- URL 解析与相对链接 ---- */
static int b_parse_url(const char *in, struct br_url *u, const struct br_url *base)
{
    const char *s = in;
    b_zero(u, sizeof *u);
    while (*s == ' ' || *s == '\t') s++;
    if (!*s) return -1;

    /* 页内锚点（#xxx）：沿用当前页面，不当作新路径去请求 */
    if (*s == '#') {
        if (!base) return -1;
        *u = *base;
        for (int i = 0; u->path[i]; i++) if (u->path[i] == '#') { u->path[i] = 0; break; }
        return 0;
    }

    u->http = 1; u->https = 0; u->port = 80;
    if (base && base->http) { u->https = base->https; u->port = base->port; }
    if (b_starti(s, "https://")) {
        s += 8; u->https = 1; u->port = 443;
    } else if (b_starti(s, "http://")) {
        s += 7; u->https = 0; u->port = 80;
    } else if (b_starti(s, "file://")) {
        s += 7; u->http = 0; u->https = 0;
    } else if (*s == '/') {
        /* 以 / 开头：HTTP 页面上是「主机根相对路径」，本地页面才是文件系统绝对路径 */
        if (base && base->http) {
            u->http = 1; u->https = base->https;
            b_copy(u->host, (int)sizeof u->host, base->host);
            u->port = base->port;
            if (b_copy(u->path, (int)sizeof u->path, s) < 0) return -1;
            goto path_done;
        } else u->http = 0; u->https = 0;
    } else if (s[0] == ':' || b_streq(s, "about:blank")) {
        return -1;                       /* 暂不支持的 scheme */
    } else {
        /* 无 scheme：先判是不是 host[:port]/path；带冒号一定是 host，
           只有文件名形态（如 page.html）且当前是 HTTP 页时按相对路径。 */
        int has_colon = 0, has_slash = 0, dot_first = 0;
        for (const char *p = s; *p && *p != '?'; p++) {
            if (*p == ':') { has_colon = 1; break; }
            if (*p == '/') break;
            if (*p == '.') dot_first = 1;
        }
        for (const char *p = s; *p && *p != '?'; p++) if (*p == '/') { has_slash = 1; break; }
        if (base && base->http && !has_colon && (!has_slash || !dot_first)) {
            /* 形如 "page2.html" 或 "dir/page.html"：相对当前页面「所在目录」，
               而不是把新路径接在页面文件名后面（/dir/index.html + page2.html
               → /dir/page2.html，旧实现会得到 /dir/index.html/page2.html）。 */
            u->http = 1; u->https = base->https;
            b_copy(u->host, (int)sizeof u->host, base->host);
            u->port = base->port;
            int n = 0, cut = 0;
            while (base->path[n] && n < (int)sizeof u->path - 2) {
                u->path[n] = base->path[n];
                if (base->path[n] == '/') cut = n + 1;
                n++;
            }
            if (cut == 0) { u->path[0] = '/'; cut = 1; }
            n = cut;
            if (n < 1) n = 1;
            if (n < (int)sizeof u->path - 1 && u->path[n - 1] != '/')
                u->path[n++] = '/';
            u->path[n] = 0;
            if (b_copy(u->path + n, (int)sizeof u->path - n, s) < 0) return -1;
            goto path_done;
        } else if (!has_colon && !(base && base->http) &&
                   !b_starti(s, "localhost")) {
            u->http = 0;
            goto local_path;
        }
    }

    if (u->http) {
        const char *p = s;
        while (*p && *p != '/' && *p != '?' && *p != ':' && *p != ' ') p++;
        int hl = (int)(p - s);
        if (hl <= 0 || hl >= (int)sizeof u->host) return -1;
        for (int i = 0; i < hl; i++) {
            char c = s[i];
            if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
                  (c >= '0' && c <= '9') || c == '.' || c == '-')) return -1;
            u->host[i] = c;
        }
        u->host[hl] = 0;
        if (*p == ':') {
            p++;
            int port = 0, dig = 0;
            while (*p >= '0' && *p <= '9' && dig < 5) { port = port * 10 + (*p - '0'); p++; dig++; }
            if (!dig || port <= 0 || port > 65535) return -1;
            u->port = port;
        }
        s = p;
        if (!*s || *s == '?') {
            b_copy(u->path, (int)sizeof u->path, "/");
        } else {
            if (*s != '/') return -1;
            if (b_copy(u->path, (int)sizeof u->path, s) < 0) return -1;
        }
    } else {
local_path:
        if (b_copy(u->path, (int)sizeof u->path, s) < 0) return -1;
        if (u->path[0] != '/') {
            char tmp[192];
            int n = 0;
            if (base && !base->http) {
                /* 相对当前页面所在目录：取 base.path 最后一个 '/' 之前 */
                int cut = 0;
                while (base->path[n] && n < 150) {
                    tmp[n] = base->path[n];
                    if (base->path[n] == '/') cut = n + 1;
                    n++;
                }
                if (cut == 0) { tmp[0] = '/'; cut = 1; }
                n = cut;
            } else {
                const char *bp = "/home/";
                int k = 0;
                while (bp[k] && n < 150) { tmp[n++] = bp[k++]; }
            }
            tmp[n] = 0;
            if (n > 0 && tmp[n - 1] != '/' && n < 180) tmp[n++] = '/';
            int q = 0; while (u->path[q] && n + q < 180) { tmp[n + q] = u->path[q]; q++; }
            tmp[n + q] = 0;
            if (b_copy(u->path, (int)sizeof u->path, tmp) < 0) return -1;
        }
    }
path_done:
    /* 去掉 #fragment：锚点只做页内定位，不应拼进请求路径或本地文件名 */
    for (int i = 0; u->path[i]; i++)
        if (u->path[i] == '#') { u->path[i] = 0; break; }
    /* 控制字符 / 空白拒绝 */
    for (const char *p = u->path; *p; p++)
        if ((unsigned char)*p < 32 || *p == ' ') return -1;
    return 0;
}

static void b_format_url(const struct br_url *u, char *out, int cap)
{
    if (u->http) {
        int n = 0;
        const char *pre = u->https ? "https://" : "http://";
        while (*pre && n < cap - 1) out[n++] = *pre++;
        n += b_copy(out + n, cap - n, u->host);
        if (out[n] == 0 && u->port != (u->https ? 443 : 80) && n + 8 < cap) {
            out[n++] = ':';
            int v = u->port, t[5], k = 0;
            do { t[k++] = v % 10; v /= 10; } while (v);
            while (k) out[n++] = (char)('0' + t[--k]);
            out[n] = 0;
        }
        const char *p = u->path;
        while (*p && n < cap - 1) out[n++] = *p++;
        out[n] = 0;
    } else {
        b_copy(out, cap, u->path);
    }
}

static void b_resolve_href(const char *href, const struct br_url *base, char *out, int cap)
{
    struct br_url u;
    if (!href || !*href || b_parse_url(href, &u, base) != 0) { out[0] = 0; return; }
    b_format_url(&u, out, cap);
}

/* ---- HTTP：响应头解析、状态码、Content-Type、重定向 ---- */
static int b_hdr_end(const char *buf, int total)
{
    for (int i = 0; i + 3 < total; i++)
        if (buf[i] == '\r' && buf[i+1] == '\n' && buf[i+2] == '\r' && buf[i+3] == '\n')
            return i + 4;
    for (int i = 0; i + 1 < total; i++)
        if (buf[i] == '\n' && buf[i+1] == '\n') return i + 2;
    return -1;
}
static int b_http_status(const char *buf, int total)
{
    if (total < 12) return 0;
    if (!(buf[0] == 'H' && buf[1] == 'T' && buf[2] == 'T' && buf[3] == 'P')) return 0;
    if (buf[8] != ' ') return 0;
    if (buf[9] < '0' || buf[9] > '9' || buf[10] < '0' || buf[10] > '9' ||
        buf[11] < '0' || buf[11] > '9') return 0;
    return (buf[9] - '0') * 100 + (buf[10] - '0') * 10 + (buf[11] - '0');
}
static char b_lowerc(char c)
{
    return (c >= 'A' && c <= 'Z') ? (char)(c + 32) : c;
}
/* 在响应头 [0, hlen) 里查 name: value（不区分大小写），值去首尾空白。
   返回 1=找到；out 始终 NUL 结尾。 */
static int b_hdr_find(const char *buf, int hlen, const char *name, char *out, int cap)
{
    int nl = 0;
    while (name[nl]) nl++;
    if (cap <= 0) return 0;
    out[0] = 0;
    for (int i = 0; i < hlen; ) {
        int ls = i;
        while (i < hlen && buf[i] != '\n') i++;
        int le = i;
        if (i < hlen) i++;
        if (le > ls && buf[le - 1] == '\r') le--;
        if (ls == 0) continue;                    /* 状态行 */
        if (le == ls) break;                      /* 空行 */
        int k = 0;
        while (k < nl && ls + k < le && b_lowerc(buf[ls + k]) == b_lowerc(name[k])) k++;
        if (k != nl || ls + k >= le || buf[ls + k] != ':') continue;
        int vs = ls + k + 1;
        while (vs < le && (buf[vs] == ' ' || buf[vs] == '\t')) vs++;
        int vn = 0;
        while (vs < le && vn < cap - 1) out[vn++] = buf[vs++];
        while (vn > 0 && (out[vn - 1] == ' ' || out[vn - 1] == '\t')) vn--;
        out[vn] = 0;
        return 1;
    }
    return 0;
}

/* ---- 统一传输层：http 直连 tcp.c，https 在 tcp 上叠加 TLS 1.2 ---- */
/* 返回 0 成功；-1 连接失败；-2 TLS 握手失败；-3 证书验证失败 */
static int b_net_connect(const struct br_url *u, u32 ip)
{
    tcp_close();
    if (tcp_connect(ip, (unsigned short)u->port, 4000) != 0) return -1;
    if (u->https) {
        int r = loongos_tls_open(u->host, u->port, 8000);
        if (r != 0) { tcp_close(); return (r == TLS_E_VERIFY) ? -3 : -2; }
    }
    return 0;
}
static int b_net_send(const struct br_url *u, const void *buf, int len)
{
    return u->https ? loongos_tls_write(buf, len) : tcp_send(buf, len);
}
static int b_net_recv(const struct br_url *u, void *buf, int max, int timeout_ms)
{
    return u->https ? loongos_tls_read(buf, max, timeout_ms) : tcp_recv(buf, max, timeout_ms);
}
static void b_net_close(const struct br_url *u)
{
    if (u->https) loongos_tls_close();
    tcp_close();
}
/* 当前连接是否已收到对端关闭（EOF）：用于无 Content-Length 的响应及时收尾 */
static int b_net_eof(const struct br_url *u)
{
    if (u->https) return g_tls_eof;
    int ts = tcp_state();
    return ts == 0 || ts == 6;      /* CLOSED / CLOSE_WAIT */
}

/* ---- HTTP/1.1 GET（tcp.c 之上；chunked + gzip/deflate + 重定向 + TLS）
 * 支持 301/302/303/307/308 重定向（最多 4 跳，Location 支持相对地址，可跨 http/https），
 * 输出最终 URL 到 *u、状态码到 *status、Content-Type 到 ctype；响应体已解码：
 * Transfer-Encoding: chunked 已拆块，Content-Encoding: gzip/deflate 已解压。
 * maxbody: 解码后主体上限（超过截断；Content-Length 明确超限且未压缩 → -3）。
 * 返回 0 成功；-1 网络/解析失败；-2 HTTP 状态非 2xx / 重定向异常；
 * -3 响应超过上限（调用方应报 BR_E_BIG）；-4 TLS 证书验证失败。 ---- */
static int b_hdr_has_token(const char *val, const char *tok)
{
    int tl = 0;
    while (tok[tl]) tl++;
    for (int i = 0; val[i]; i++) {
        int k = 0;
        while (val[i + k] && k < tl && b_lowerc(val[i + k]) == b_lowerc(tok[k])) k++;
        if (k == tl) {
            char before = i > 0 ? val[i - 1] : ',';
            char after = val[i + tl];
            if ((before == ',' || before == ' ' || before == '\t') &&
                (after == 0 || after == ',' || after == ' ' || after == '\t'))
                return 1;
        }
    }
    return 0;
}

/* chunked 解码（原地）。返回解码后长度；-1 格式错误。末尾不完整时保留已解出的整块。 */
static int b_dechunk(char *buf, int len)
{
    int r = 0, w = 0;
    while (r < len) {
        int sz = 0, dig = 0;
        while (r < len) {
            char c = buf[r];
            int v = (c >= '0' && c <= '9') ? c - '0' :
                    (c >= 'a' && c <= 'f') ? c - 'a' + 10 :
                    (c >= 'A' && c <= 'F') ? c - 'A' + 10 : -1;
            if (v < 0) break;
            if (sz > 0x100000) return -1;
            sz = sz * 16 + v;
            dig++;
            r++;
        }
        if (!dig) return -1;
        while (r < len && buf[r] != '\n') r++;      /* 跳过 chunk 扩展 / CR */
        if (r >= len) break;
        r++;
        if (sz == 0) break;                          /* 终止块 */
        int avail = len - r;
        int n = sz < avail ? sz : avail;
        for (int i = 0; i < n; i++) buf[w++] = buf[r + i];
        r += n;
        if (n < sz) break;                           /* 半截连接：留已解部分 */
        if (r < len && buf[r] == '\r') r++;
        if (r < len && buf[r] == '\n') r++;
    }
    return w;
}

/* Content-Encoding 解码：成功且换缓冲返回 1；不需要解码返回 0；失败 -1。 */
static int b_decompress(const char *in, int inlen, const char *enc, int maxout,
                        char **out, int *outlen)
{
    if (!enc[0] || b_starti(enc, "identity")) return 0;
    int is_gzip = b_starti(enc, "gzip") || b_starti(enc, "x-gzip");
    int is_deflate = b_starti(enc, "deflate");
    if (!is_gzip && !is_deflate) return -1;
    char *dst = (char *)kmalloc((u32)maxout + 1);
    if (!dst) return -1;
    int r;
    if (is_gzip) {
        r = los_gzip_inflate((const unsigned char *)in, inlen,
                             (unsigned char *)dst, maxout);
    } else {
        r = los_zlib_inflate((const unsigned char *)in, inlen,
                             (unsigned char *)dst, maxout);
        if (r < 0 && r != LOS_INFLATE_TRUNC)
            r = los_deflate_inflate((const unsigned char *)in, inlen,
                                    (unsigned char *)dst, maxout);
    }
    if (r < 0 && r != LOS_INFLATE_TRUNC) { kfree(dst); return -1; }
    if (r == LOS_INFLATE_TRUNC) r = maxout;
    dst[r] = 0;
    *out = dst;
    *outlen = r;
    return 1;
}

static int b_build_get(char *out, int cap, const struct br_url *u)
{
    int n = 0;
    const char *a = "GET ";
    while (*a && n < cap - 1) out[n++] = *a++;
    for (int i = 0; u->path[i] && n < cap - 1; i++) out[n++] = u->path[i];
    const char *b = " HTTP/1.1\r\nHost: ";
    while (*b && n < cap - 1) out[n++] = *b++;
    for (int i = 0; u->host[i] && n < cap - 1; i++) out[n++] = u->host[i];
    if (u->port != (u->https ? 443 : 80) && n < cap - 10) {
        char d[8];
        int k = 0, v = u->port;
        out[n++] = ':';
        do { d[k++] = (char)('0' + v % 10); v /= 10; } while (v && k < 6);
        while (k > 0 && n < cap - 1) out[n++] = d[--k];
    }
    const char *c = "\r\nUser-Agent: LoongOS-Safari/71.0\r\nAccept: */*\r\n"
                    "Accept-Encoding: gzip, deflate\r\nConnection: close\r\n\r\n";
    while (*c && n < cap - 1) out[n++] = *c++;
    out[n] = 0;
    return n;
}

/* 已收全响应体？（按 Content-Length / chunked 终止标记；都没有则靠对端关闭） */
static int b_http_body_done(const char *buf, int total)
{
    int off = b_hdr_end(buf, total);
    if (off <= 0) return 0;
    char clv[24];
    clv[0] = 0;
    if (b_hdr_find(buf, off, "content-length", clv, (int)sizeof clv)) {
        int v = 0, d = 0;
        for (int i = 0; clv[i] >= '0' && clv[i] <= '9' && d < 9; i++, d++)
            v = v * 10 + (clv[i] - '0');
        if (d && total >= off + v) return 1;
    }
    char te[64];
    te[0] = 0;
    if (b_hdr_find(buf, off, "transfer-encoding", te, (int)sizeof te) &&
        b_hdr_has_token(te, "chunked")) {
        if (total >= off + 5) {
            const char *e = buf + total - 5;
            if (e[0] == '0' && e[1] == '\r' && e[2] == '\n' && e[3] == '\r' && e[4] == '\n')
                return 1;
        }
    }
    return 0;
}

static int b_http_get_max(struct br_url *u, char **body, int *len, int *status,
                          char *ctype, int ctcap, int maxbody)
{
    *status = 0;
    if (maxbody < 1024) maxbody = 1024;
    int maxraw = maxbody + 32768;
    g_http_dbg_stage = 0;
    g_http_dbg_total = 0;
    g_http_dbg_off = 0;
    g_http_dbg_blen = 0;
    g_http_dbg_dechunk = 0;
    g_http_dbg_dr = 0;
    g_http_dbg_ilen = 0;
    g_http_dbg_dlen = 0;
    g_http_dbg_idle = 0;
    g_http_dbg_tries = 0;
    for (int hop = 0; hop < 5; hop++) {
        u32 ip = 0;
        if (net_dns_resolve(u->host, &ip) != 0) { g_http_dbg_stage = 100; return -1; }
        char loc[BR_URL_MAX];
        loc[0] = 0;
        int final_st = 0, redirect = 0;

        for (int attempt = 0; attempt < 2; attempt++) {
            int cr = b_net_connect(u, ip);
            if (cr == -3) return -4;         /* 证书验证失败：不重试 */
            if (cr != 0) continue;

            char req[768];
            int rn = b_build_get(req, (int)sizeof req, u);
            if (b_net_send(u, req, rn) != rn) { b_net_close(u); continue; }

            int cap = 8192;
            if (cap > maxraw) cap = maxraw;
            char *buf = (char *)kmalloc((u32)cap + 1);
            if (!buf) { b_net_close(u); continue; }
            int total = 0, idle = 0, tries = 0;
            char chunk[1024];
            for (; tries < 16384; tries++) {
                if (total > 0 && b_http_body_done(buf, total)) break;
                int got = b_net_recv(u, chunk, (int)sizeof chunk, 4000);
                if (got <= 0) {
                    if (total == 0) break;
                    if (b_http_body_done(buf, total)) break;
                    if (b_net_eof(u)) break;     /* 对端已关闭：body 到此为止 */
                    if (++idle >= 6) break;      /* 连续约 24 秒无新数据 */
                    continue;
                }
                idle = 0;
                if (total + got > maxraw) got = maxraw - total;
                if (got <= 0) break;
                if (total + got > cap) {
                    int ncap = cap * 2;
                    while (ncap < total + got) ncap *= 2;
                    if (ncap > maxraw) ncap = maxraw;
                    char *nb = (char *)kmalloc((u32)ncap + 1);
                    if (!nb) break;
                    for (int i = 0; i < total; i++) nb[i] = buf[i];
                    kfree(buf);
                    buf = nb;
                    cap = ncap;
                }
                for (int i = 0; i < got; i++) buf[total + i] = chunk[i];
                total += got;
                if (total >= maxraw) break;
            }
            g_http_dbg_total = total;
            g_http_dbg_idle = idle;
            g_http_dbg_tries = tries;
            b_net_close(u);
            if (total <= 0) { g_http_dbg_stage = 102; kfree(buf); continue; }

            int body_off = b_hdr_end(buf, total);
            g_http_dbg_off = body_off;
            int st = body_off > 0 ? b_http_status(buf, total) : 0;
            if (body_off < 0 || st <= 0) { g_http_dbg_stage = 103; kfree(buf); continue; }
            *status = st;
            final_st = st;
            if (st >= 300 && st < 400) {
                char lv[BR_URL_MAX];
                lv[0] = 0;
                if (b_hdr_find(buf, body_off, "location", lv, (int)sizeof lv)) {
                    b_copy(loc, sizeof loc, lv);
                    kfree(buf);
                    redirect = 1;
                    break;
                }
                kfree(buf);
                g_http_dbg_stage = 104;
                return -2;
            }
            if (st < 200 || st >= 300) { kfree(buf); g_http_dbg_stage = 105; return -2; }
            if (ctcap > 0) {
                ctype[0] = 0;
                b_hdr_find(buf, body_off, "content-type", ctype, ctcap);
            }

            char te[64], ce[48], clv[24];
            te[0] = 0; ce[0] = 0; clv[0] = 0;
            int chunked = b_hdr_find(buf, body_off, "transfer-encoding", te, (int)sizeof te) &&
                          b_hdr_has_token(te, "chunked");
            int has_ce = b_hdr_find(buf, body_off, "content-encoding", ce, (int)sizeof ce) && ce[0];
            if (b_hdr_find(buf, body_off, "content-length", clv, (int)sizeof clv)) {
                int v = 0, d = 0;
                for (int i = 0; clv[i] >= '0' && clv[i] <= '9' && d < 9; i++, d++)
                    v = v * 10 + (clv[i] - '0');
                if (d && v > maxbody && !has_ce && !chunked) {
                    kfree(buf);
                    g_http_dbg_stage = 106;
                    return -3;
                }
            }

            int blen = total - body_off;
            if (blen < 0) blen = 0;
            g_http_dbg_blen = blen;
            for (int i = 0; i < blen; i++) buf[i] = buf[body_off + i];
            buf[blen] = 0;
            if (chunked) {
                int w = b_dechunk(buf, blen);
                g_http_dbg_dechunk = w;
                if (w < 0) { kfree(buf); g_http_dbg_stage = 107; return -2; }
                blen = w;
                buf[blen] = 0;
            }
            g_http_dbg_ilen = blen;
            if (has_ce) {
                char *dv = 0;
                int dl = 0;
                int dr = b_decompress(buf, blen, ce, maxbody, &dv, &dl);
                g_http_dbg_dr = dr;
                g_http_dbg_dlen = dl;
                if (dr < 0) { kfree(buf); g_http_dbg_stage = 108; return -2; }
                if (dr == 1) {
                    kfree(buf);
                    buf = dv;
                    blen = dl;
                }
            }
            g_http_dbg_stage = 109;
            if (blen > maxbody) blen = maxbody;
            buf[blen] = 0;
            *body = buf;
            *len = blen;
            return 0;
        }
        if (redirect) {
            if (!loc[0] || hop >= 4) return -2;
            struct br_url nu;
            if (b_parse_url(loc, &nu, u) != 0 || !nu.http) return -2;
            *u = nu;
            continue;
        }
        if (final_st > 0) return -2;
        g_http_dbg_stage = 101;
        return -1;
    }
    return -2;
}

static int b_http_get_ex(struct br_url *u, char **body, int *len, int *status,
                         char *ctype, int ctcap)
{
    return b_http_get_max(u, body, len, status, ctype, ctcap, BR_PAGE_MAX);
}

/* ---- 目录列表 / 本地文件 ---- */
struct br_dir_ctx {
    struct br_url base;
    int n;
};
static void b_dir_add(struct br_dir_ctx *ctx, const char *name, int isdir)
{
    if (ctx->n >= BR_LINK_MAX || !name || b_streq(name, ".") || b_streq(name, "..")) return;
    struct br_line *ln = &g_lines[g_lines_n];
    struct br_link *lk = &g_links[g_links_n];
    if (g_lines_n >= BR_LINE_MAX || g_links_n >= BR_LINK_MAX) return;
    b_zero(ln, sizeof *ln);
    b_zero(lk, sizeof *lk);
    char full[180];
    int n = 0;
    while (ctx->base.path[n] && n < 140) { full[n] = ctx->base.path[n]; n++; }
    if (n > 0 && full[n - 1] != '/') full[n++] = '/';
    int q = 0; while (name[q] && n + q < 160) { full[n + q] = name[q]; q++; }
    full[n + q] = 0;
    b_copy(ln->text, BR_LINE_CHARS, name);
    if (isdir) { int t = 0; while (ln->text[t] && t < BR_LINE_CHARS - 3) t++; ln->text[t++] = '/'; ln->text[t] = 0; }
    ln->link = g_links_n;
    b_resolve_href(full, &ctx->base, lk->url, BR_URL_MAX);
    lk->line = g_lines_n;
    /* 同步可读文本到 g_safari_buf（兼容旧符号与复制） */
    int bl = 0; while (g_safari_buf[bl] && bl < BR_BUF_MAX - 2) bl++;
    int k = 0;
    while (ln->text[k] && bl < BR_BUF_MAX - 2) g_safari_buf[bl++] = ln->text[k++];
    if (bl < BR_BUF_MAX - 2) g_safari_buf[bl++] = '\n';
    g_safari_buf[bl] = 0;
    g_safari_len = bl;
    g_lines_n++; g_links_n++; ctx->n++;
}
static void b_fs_dir_cb(const struct dirent *de, int ino, void *arg)
{
    if (!de || !de->inum) return;
    b_dir_add((struct br_dir_ctx *)arg, de->name, fs_isdir(ino) > 0);
}
static void b_vfs_dir_cb(const char *name, u16 type, u32 size, void *arg)
{
    (void)size;
    b_dir_add((struct br_dir_ctx *)arg, name, type == FS_T_DIR);
}

/* 本地读取：文件按真实大小 kmalloc 整块读入（上限 BR_PAGE_MAX，不再在 4095B
   处静默截断）；目录返回 1（已填好 g_lines/g_links）；失败返回 -1 并置 err。 */
static int b_load_local(const struct br_url *u, char **out, int *outlen)
{
    *out = 0; *outlen = 0;
    int ino = fs_lookup(u->path);
    if (ino >= 0) {
        if (fs_isdir(ino) > 0) {
            struct br_dir_ctx ctx;
            b_zero(&ctx, sizeof ctx);
            ctx.base = *u;
            fs_list(ino, b_fs_dir_cb, &ctx);
            /* 目录页：返回 >0 让调用方走「已排版」路径 */
            return 1;
        }
        int size = fs_filesize(ino);
        if (size < 0) { g_browser_err = BR_E_IO; return -1; }
        if (size > BR_PAGE_MAX) { g_browser_err = BR_E_BIG; return -1; }
        char *buf = (char *)kmalloc((u32)size + 1);
        if (!buf) { g_browser_err = BR_E_BIG; return -1; }
        int n = size > 0 ? fs_readfile(ino, (u8 *)buf, (u32)size) : 0;
        if (n < 0) { kfree(buf); g_browser_err = BR_E_IO; return -1; }
        buf[n] = 0;
        *out = buf; *outlen = n;
        return 0;
    }
    struct vstat st;
    if (vfs_stat_path(u->path, &st) != 0) { g_browser_err = BR_E_NOTFOUND; return -1; }
    if (st.type == FS_T_DIR) {
        struct vfsmount *m; char rel[48];
        struct br_dir_ctx ctx;
        b_zero(&ctx, sizeof ctx);
        ctx.base = *u;
        if (vfs_resolve(u->path, &m, rel, (u32)sizeof rel) == 0 && m->ops && m->ops->lookup) {
            void *vh = 0;
            if (m->ops->lookup(rel, &vh) == 0 && m->ops->listdir)
                m->ops->listdir(vh, b_vfs_dir_cb, &ctx);
        }
        return 1;
    }
    if (st.size > BR_PAGE_MAX) { g_browser_err = BR_E_BIG; return -1; }
    char *buf = (char *)kmalloc((u32)BR_PAGE_MAX + 1);
    if (!buf) { g_browser_err = BR_E_BIG; return -1; }
    int n = vfs_read_path(u->path, (u8 *)buf, (u32)BR_PAGE_MAX);
    if (n < 0) { kfree(buf); g_browser_err = BR_E_IO; return -1; }
    buf[n] = 0;
    *out = buf; *outlen = n;
    return 0;
}

/* ---- 轻量 HTML 解析 ---- */
/* 折行时按 UTF-8 码点预留字节，避免把多字节字符劈到两行变成乱码。
   返回该字节开始的码点长度；续字节返回 0（空间已由前导字节预留）。 */
static int b_cp_need(unsigned char c)
{
    if (c < 0x80) return 1;
    if ((c & 0xC0) == 0x80) return 0;
    if ((c & 0xE0) == 0xC0) return 2;
    if ((c & 0xF0) == 0xE0) return 3;
    return 4;
}
static int b_entity(const char *s, char *out)
{
    if (*s != '&') return 0;
    if (b_start(s, "&amp;"))  { *out = '&'; return 5; }
    if (b_start(s, "&lt;"))   { *out = '<'; return 4; }
    if (b_start(s, "&gt;"))   { *out = '>'; return 4; }
    if (b_start(s, "&quot;")) { *out = '"'; return 6; }
    if (b_start(s, "&apos;")) { *out = '\''; return 6; }
    if (b_start(s, "&nbsp;")) { *out = ' '; return 6; }
    if (s[1] == '#') {
        int v = 0, dig = 0, k = 2;
        while (s[k] >= '0' && s[k] <= '9' && dig < 5) { v = v * 10 + (s[k] - '0'); k++; dig++; }
        if (dig && s[k] == ';' && v > 0 && v < 128) { *out = (char)v; return k + 1; }
    }
    return 0;
}

static void b_line_flush(char *cur, int *ci, const char *href, int heading, const struct br_url *base)
{
    while (*ci > 0 && cur[*ci - 1] == ' ') (*ci)--;
    if (*ci <= 0 && !href) { *ci = 0; return; }
    if (g_lines_n >= BR_LINE_MAX) { *ci = 0; return; }
    cur[*ci] = 0;
    struct br_line *ln = &g_lines[g_lines_n];
    b_zero(ln, sizeof *ln);
    b_copy(ln->text, BR_LINE_CHARS, cur);
    ln->link = -1;
    ln->heading = heading;
    if (href && *href && g_links_n < BR_LINK_MAX) {
        ln->link = g_links_n;
        g_links[g_links_n].line = g_lines_n;
        b_resolve_href(href, base, g_links[g_links_n].url, BR_URL_MAX);
        g_links_n++;
    }
    g_lines_n++;
    *ci = 0;
}

static void b_html_render(const char *html, const struct br_url *base)
{
    char cur[BR_LINE_CHARS];
    int ci = 0, heading = 0, in_title = 0, in_skip = 0, in_pre = 0;
    char href[BR_URL_MAX];
    href[0] = 0;
    g_browser_title[0] = 0;
    g_lines_n = 0; g_links_n = 0;

    const char *p = html;
    while (*p) {
        if (*p == '<') {
            if (b_start(p, "<!--")) {
                const char *e = p + 4;
                while (*e && !(e[0] == '-' && e[1] == '-' && e[2] == '>')) e++;
                p = *e ? e + 3 : e;
                continue;
            }
            const char *q = p + 1;
            int close = 0;
            if (*q == '/') { close = 1; q++; }
            const char *ns = q;
            while (*q && *q != '>' && *q != ' ' && *q != '\t' && *q != '\n' && *q != '/') q++;
            int nlen = (int)(q - ns);
            if (nlen <= 0 || nlen >= 16) {
                if (ci < BR_LINE_CHARS - 1) cur[ci++] = *p++;
                continue;
            }
            char tag[16];
            for (int i = 0; i < nlen; i++) {
                char c = ns[i];
                if (c >= 'A' && c <= 'Z') c = (char)(c + 32);
                tag[i] = c;
            }
            tag[nlen] = 0;
            const char *tagend = p;
            while (*tagend && *tagend != '>') tagend++;
            if (*tagend == '>') tagend++;

            if (b_streq(tag, "title")) { in_title = !close; }
            else if (b_streq(tag, "script") || b_streq(tag, "style")) {
                in_skip = !close;
            } else if (b_streq(tag, "pre")) {
                in_pre = !close;
            } else if (b_streq(tag, "a")) {
                if (close) {
                    b_line_flush(cur, &ci, href[0] ? href : 0, heading, base);
                    href[0] = 0; heading = 0;
                } else {
                    b_line_flush(cur, &ci, 0, 0, base);
                    /* 解析 href="..." / href='...' / href=... */
                    href[0] = 0;
                    const char *ap = q;
                    while (ap < tagend && ap + 5 < tagend) {
                        if (b_starti(ap, "href")) {
                            const char *hp = ap + 4;
                            while (hp < tagend && (*hp == ' ' || *hp == '=' || *hp == '\t')) hp++;
                            char quote = 0;
                            if (*hp == '"' || *hp == '\'') { quote = *hp; hp++; }
                            int hn = 0;
                            while (hp < tagend && *hp != quote && *hp != '>' &&
                                   !(quote == 0 && (*hp == ' ' || *hp == '\t')) &&
                                   hn < BR_URL_MAX - 1) {
                                href[hn++] = *hp++;
                            }
                            href[hn] = 0;
                            break;
                        }
                        ap++;
                    }
                }
            } else if (b_streq(tag, "img")) {
                const char *ap = q;
                char alt[64]; alt[0] = 0;
                while (ap < tagend && ap + 4 < tagend) {
                    if (b_starti(ap, "alt")) {
                        const char *hp = ap + 3;
                        while (hp < tagend && (*hp == ' ' || *hp == '=')) hp++;
                        char quote = 0;
                        if (*hp == '"' || *hp == '\'') { quote = *hp; hp++; }
                        int an = 0;
                        while (hp < tagend && *hp != quote && *hp != '>' && an < 60) alt[an++] = *hp++;
                        alt[an] = 0;
                        break;
                    }
                    ap++;
                }
                if (alt[0]) {
                    b_line_flush(cur, &ci, 0, 0, base);
                    b_copy(cur, BR_LINE_CHARS, "[图片] ");
                    ci = 0; while (cur[ci] && ci < BR_LINE_CHARS - 2) ci++;
                    b_copy(cur + ci, BR_LINE_CHARS - ci, alt);
                    while (cur[ci] && ci < BR_LINE_CHARS - 1) ci++;
                    b_line_flush(cur, &ci, 0, 0, base);
                }
            } else if (!close && (b_streq(tag, "br") || b_streq(tag, "p") ||
                      b_streq(tag, "div") || b_streq(tag, "li") || b_streq(tag, "tr") ||
                      b_streq(tag, "hr") || b_streq(tag, "h1") || b_streq(tag, "h2") ||
                      b_streq(tag, "h3") || b_streq(tag, "h4") || b_streq(tag, "h5") ||
                      b_streq(tag, "h6"))) {
                b_line_flush(cur, &ci, 0, 0, base);
                heading = (tag[0] == 'h' && tag[1] >= '1' && tag[1] <= '3') ? 1 : 0;
            } else if (close && (b_streq(tag, "p") || b_streq(tag, "div") ||
                       b_streq(tag, "li") || b_streq(tag, "h1") || b_streq(tag, "h2") ||
                       b_streq(tag, "h3"))) {
                b_line_flush(cur, &ci, 0, 0, base);
                heading = 0;
            }
            p = tagend;
            continue;
        }
        if (in_skip) { p++; continue; }
        char ch = *p;
        if (ch == '&') {
            char e = 0;
            int el = b_entity(p, &e);
            if (el) { ch = e; p += el; } else p++;
        } else p++;
        if (in_title) {
            int tl = 0; while (g_browser_title[tl] && tl < BR_TITLE_MAX - 1) tl++;
            if (tl < BR_TITLE_MAX - 1 && ch >= 32) { g_browser_title[tl] = ch; g_browser_title[tl + 1] = 0; }
            continue;
        }
        if ((ch == ' ' || ch == '\t' || ch == '\n' || ch == '\r')) {
            if (!in_pre) {
                if (ci > 0 && cur[ci - 1] != ' ' && ci < BR_LINE_CHARS - 1) cur[ci++] = ' ';
                continue;
            }
            if (ch == '\r') continue;
            if (ch == '\n') { b_line_flush(cur, &ci, 0, 0, base); continue; }
        }
        int need = b_cp_need((unsigned char)ch);
        if (need > 0 && ci + need > BR_LINE_CHARS - 1) {
            b_line_flush(cur, &ci, 0, 0, base);
            heading = 0;
        }
        if (ci < BR_LINE_CHARS - 1) cur[ci++] = ch;
    }
    b_line_flush(cur, &ci, 0, 0, base);
    if (!g_browser_title[0]) b_copy(g_browser_title, BR_TITLE_MAX, g_browser_url);
}

static void b_text_render(const char *text)
{
    g_lines_n = 0; g_links_n = 0;
    char cur[BR_LINE_CHARS];
    int ci = 0;
    for (const char *p = text; *p; p++) {
        char ch = *p;
        if (ch == '\r') continue;
        if (ch == '\n' || ch == '\t' || (unsigned char)ch < 32) {
            b_line_flush(cur, &ci, 0, 0, 0);
            continue;
        }
        int need = b_cp_need((unsigned char)ch);
        if (need > 0 && ci + need > BR_LINE_CHARS - 1)
            b_line_flush(cur, &ci, 0, 0, 0);
        if (ci < BR_LINE_CHARS - 1) cur[ci++] = ch;
    }
    b_line_flush(cur, &ci, 0, 0, 0);
    b_copy(g_browser_title, BR_TITLE_MAX, g_browser_url);
}

/* ---- 页面排版入口 ---- */
static void b_layout(const struct br_url *u, const char *raw, int len, int is_html)
{
    g_scroll = 0;
    if (!g_lines) g_lines = (struct br_line *)kmalloc((u32)(sizeof(struct br_line) * BR_LINE_MAX));
    if (!g_links) g_links = (struct br_link *)kmalloc((u32)(sizeof(struct br_link) * BR_LINK_MAX));
    if (!g_lines || !g_links) { g_browser_err = 5; return; }

    /* 同步一份到 g_safari_buf（兼容旧测试符号），截断到 4095B */
    int cp = len < BR_BUF_MAX - 1 ? len : BR_BUF_MAX - 1;
    for (int i = 0; i < cp; i++) g_safari_buf[i] = raw[i];
    g_safari_buf[cp] = 0;
    g_safari_len = len;

    if (is_html) b_html_render(raw, u);
    else         b_text_render(raw);
}

int browser_open(const char *input)
{
    struct br_url u, base;
    b_zero(&base, sizeof base);
    b_parse_url(g_browser_url, &base, 0);
    if (!base.http) {   /* 本地文件基址取所在目录，供相对链接解析 */
        int k = 0, last = -1;
        while (base.path[k] && k < 120) { if (base.path[k] == '/') last = k; k++; }
        if (last >= 0) base.path[last + 1] = 0;
    }
    /* 用户在地址栏显式输入 /path 或 file:// 时，一律按本地路径，不受当前 HTTP 页影响 */
    if (input[0] == '/' || b_starti(input, "file://")) b_zero(&base, sizeof base);
    g_browser_content_type[0] = 0;
    g_browser_http_status = 0;
    g_browser_binary = 0;
    if (b_parse_url(input, &u, &base) != 0) {
        /* 保留用户输入的非法地址：错误页与地址栏都应显示它，而不是上一次的旧路径 */
        b_copy(g_browser_url, BR_URL_MAX, input);
        g_browser_err = BR_E_URL;
        g_browser_mode = 0;
        g_browser_title[0] = 0;
        return -1;
    }
    b_format_url(&u, g_browser_url, BR_URL_MAX);
    g_browser_mode = u.http;
    g_browser_err = 0;
    g_browser_loading = 1;
    g_scroll = 0;
    g_lines_n = 0; g_links_n = 0;
    g_browser_title[0] = 0;

    char *raw = 0;
    char note[320];
    int len = 0, is_html = 0, owned = 0;
    if (!u.http) { g_safari_buf[0] = 0; g_safari_len = 0; }
    if (u.http) {
        int st = 0;
        int gr = b_http_get_ex(&u, &raw, &len, &st, g_browser_content_type,
                               (int)sizeof g_browser_content_type);
        if (gr != 0) {
            g_browser_http_status = st;
            g_browser_err = (gr == -3) ? BR_E_BIG :
                            (gr == -4) ? BR_E_TLS : (st ? BR_E_HTTP : BR_E_NET);
            g_browser_loading = 0;
            return -1;
        }
        g_browser_http_status = st;
        b_format_url(&u, g_browser_url, BR_URL_MAX);   /* 重定向后显示最终 URL */
        owned = 1;
        const char *ct = g_browser_content_type;
        if (!ct[0] || b_starti(ct, "text/html") || b_starti(ct, "application/xhtml")) {
            is_html = 1;
        } else if (b_starti(ct, "text/") || b_starti(ct, "application/json") ||
                   b_starti(ct, "application/xml") || b_starti(ct, "application/javascript")) {
            is_html = 0;               /* 纯文本/JSON 不走 HTML 标签解析 */
        } else {
            /* 二进制资源：不把乱码排版出来，换成下载提示页 */
            g_browser_binary = 1;
            int np = 0;
            const char *a1 = "二进制资源（";
            while (*a1 && np < 300) note[np++] = *a1++;
            for (int i = 0; ct[i] && np < 280; i++) note[np++] = ct[i];
            const char *a2 = "，";
            while (*a2 && np < 300) note[np++] = *a2++;
            char d[16]; int dn = 0, v = len;
            if (v == 0) d[dn++] = '0';
            while (v > 0 && dn < 15) { d[dn++] = (char)('0' + v % 10); v /= 10; }
            for (int i = dn - 1; i >= 0 && np < 300; i--) note[np++] = d[i];
            const char *a3 = " 字节）\n浏览器不直接渲染此类型\n点击工具栏下载按钮保存到 /home/downloads\n";
            for (const char *q = a3; *q && np < 318; q++) note[np++] = *q;
            note[np] = 0;
            if (owned) kfree(raw);
            raw = note; len = np; owned = 0; is_html = 0;
        }
    } else {
        int dr = b_load_local(&u, &raw, &len);
        if (dr < 0) { g_browser_loading = 0; return -1; }
        if (dr == 1) {                 /* 目录：已填好 g_lines/g_links */
            g_browser_loading = 0;
            b_copy(g_browser_title, BR_TITLE_MAX, g_browser_url);
            return 0;
        }
        owned = 1;
        /* 含 <html / <tag> 特征才按 HTML 解析，纯文件保持原样 */
        for (int i = 0; i + 5 < len && i < 256; i++) {
            if (raw[i] == '<' && (b_starti(raw + i + 1, "html") ||
                b_starti(raw + i + 1, "head") || b_starti(raw + i + 1, "body") ||
                b_starti(raw + i + 1, "title") || b_starti(raw + i + 1, "a "))) {
                is_html = 1; break;
            }
        }
    }
    if (len > BR_PAGE_MAX) { if (owned) kfree(raw); g_browser_err = BR_E_BIG; g_browser_loading = 0; return -1; }
    b_layout(&u, raw, len, is_html);
    if (owned) kfree(raw);
    g_browser_loading = 0;
    return g_browser_err ? -1 : 0;
}

void browser_close(void)
{
    if (g_lines) { kfree(g_lines); g_lines = 0; }
    if (g_links) { kfree(g_links); g_links = 0; }
    g_lines_n = g_links_n = 0;
    g_browser_err = 0;
}
void browser_scroll(int d)
{
    g_scroll += d;
    if (g_scroll < 0) g_scroll = 0;
    int max = g_lines_n - g_view_rows;
    if (max < 0) max = 0;
    if (g_scroll > max) g_scroll = max;
}
int browser_line_count(void) { return g_lines_n; }
int browser_link_count(void) { return g_links_n; }

/* ---- 正文绘制：沿用 Safari 原有坐标系（正文从 c.y+104 起，18px 行距） ---- */
int browser_content_draw(struct gfx_rect c)
{
    int maxw = c.w - 80;
    if (maxw < 8) maxw = 8;
    int top = c.y + 104;
    int bottom = c.y + c.h - 18;
    int rows = bottom >= top ? (bottom - top) / 18 + 1 : 0;
    if (rows < 1) rows = 1;
    g_view_rows = rows;
    int maxs = g_lines_n - rows;
    if (maxs < 0) maxs = 0;
    if (g_scroll > maxs) g_scroll = maxs;
    if (g_scroll < 0) g_scroll = 0;
    for (int i = g_scroll; i < g_lines_n; i++) {
        int yy = top + (i - g_scroll) * 18;
        if (yy > bottom) break;
        struct br_line *ln = &g_lines[i];
        u32 col = ln->link >= 0 ? 0x007AFF : (ln->heading ? 0x1d1d1f : 0x3a3a3c);
        gfx_text(c.x + 40, yy, ln->text, col, 0xFFFFFFFF);
        if (ln->link >= 0 && ln->link < g_links_n) {
            /* 链接下划线 */
            int tw = gfx_text_w(ln->text);
            if (tw > maxw) tw = maxw;
            gfx_fill((struct gfx_rect){c.x + 40, yy + 15, tw, 1}, 0x9AC4FF);
        }
    }
    return g_lines_n;
}

/* ---- 链接命中（点击与悬停共用） ---- */
static int b_link_at(struct gfx_rect c, int x, int y, char *out, int cap)
{
    int bottom = c.y + c.h - 18;
    if (x < c.x + 40 || y < c.y + 104 || y > bottom) return 0;
    int row = (y - (c.y + 104)) / 18;
    int idx = g_scroll + row;
    if (idx < 0 || idx >= g_lines_n) return 0;
    struct br_line *ln = &g_lines[idx];
    if (ln->link < 0 || ln->link >= g_links_n) return 0;
    int tw = gfx_text_w(ln->text);
    if (x > c.x + 40 + tw + 4) return 0;
    return b_copy(out, cap, g_links[ln->link].url) > 0 ? 1 : 0;
}

int browser_content_click(struct gfx_rect c, int x, int y, char *out, int cap)
{
    return b_link_at(c, x, y, out, cap);
}

int browser_hover_link(struct gfx_rect c, int x, int y, char *out, int cap)
{
    return b_link_at(c, x, y, out, cap);
}

/* ============================ 下载 ============================ */

static int b_dirname(const char *path, char *out, int cap)
{
    int last = -1;
    for (int i = 0; path[i]; i++) if (path[i] == '/') last = i;
    if (last < 0) {
        if (cap < 2) return -1;
        out[0] = '.'; out[1] = 0;
        return 0;
    }
    if (last == 0) {
        if (cap < 2) return -1;
        out[0] = '/'; out[1] = 0;
        return 0;
    }
    if (last >= cap) return -1;
    for (int i = 0; i < last; i++) out[i] = path[i];
    out[last] = 0;
    return 0;
}

static int b_ensure_dir(const char *dir)
{
    int ino = fs_lookup(dir);
    if (ino >= 0) return fs_isdir(ino) > 0 ? 0 : -1;
    ino = fs_mkdir(dir);
    return ino >= 0 ? 0 : -1;
}

static void b_sanitize_name(const char *path, char *out, int cap)
{
    int end = 0;
    while (path[end] && path[end] != '?' && path[end] != '#') end++;
    int slash = -1;
    for (int i = 0; i < end; i++) if (path[i] == '/') slash = i;
    int n = 0;
    for (int i = slash + 1; i < end && n < cap - 8; i++) {
        unsigned char c = (unsigned char)path[i];
        if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
            (c >= '0' && c <= '9') || c == '.' || c == '_' || c == '-' || c >= 0x80)
            out[n++] = (char)c;
        else
            out[n++] = '_';
    }
    while (n > 0 && out[n - 1] == '.') n--;
    while (n > 0 && out[0] == '.') {
        for (int k = 0; k + 1 < n; k++) out[k] = out[k + 1];
        n--;
    }
    if (n == 0) { b_copy(out, cap, "index"); return; }
    out[n] = 0;
}

static int b_has_ext(const char *name)
{
    int dot = -1;
    for (int i = 0; name[i]; i++) if (name[i] == '.') dot = i;
    return dot > 0;
}

static const char *b_ext_for_ctype(const char *ct)
{
    if (b_starti(ct, "text/html") || b_starti(ct, "application/xhtml")) return ".html";
    if (b_starti(ct, "text/plain")) return ".txt";
    if (b_starti(ct, "text/css")) return ".css";
    if (b_starti(ct, "text/csv")) return ".csv";
    if (b_starti(ct, "application/json")) return ".json";
    if (b_starti(ct, "application/xml") || b_starti(ct, "text/xml")) return ".xml";
    if (b_starti(ct, "image/png")) return ".png";
    if (b_starti(ct, "image/jpeg")) return ".jpg";
    if (b_starti(ct, "image/gif")) return ".gif";
    if (b_starti(ct, "image/webp")) return ".webp";
    if (b_starti(ct, "image/bmp")) return ".bmp";
    if (b_starti(ct, "application/pdf")) return ".pdf";
    if (b_starti(ct, "application/zip")) return ".zip";
    return ".bin";
}

static void b_make_unique(char *path, int cap)
{
    if (fs_lookup(path) < 0) return;
    char dir[140], base[72];
    int len = 0, last = -1;
    while (path[len] && len < cap - 1) { if (path[len] == '/') last = len; len++; }
    int dl = last + 1;
    if (dl >= (int)sizeof dir) dl = (int)sizeof dir - 1;
    for (int i = 0; i < dl; i++) dir[i] = path[i];
    dir[dl] = 0;
    b_copy(base, (int)sizeof base, path + last + 1);
    int dot = -1;
    for (int i = 0; base[i]; i++) if (base[i] == '.') dot = i;
    char stem[72], ext[16];
    if (dot > 0) {
        for (int i = 0; i < dot; i++) stem[i] = base[i];
        stem[dot] = 0;
        b_copy(ext, (int)sizeof ext, base + dot);
    } else {
        b_copy(stem, (int)sizeof stem, base);
        ext[0] = 0;
    }
    for (int k = 1; k < 1000; k++) {
        char num[8], rev[8];
        int nn = 0, v = k;
        while (v > 0) { rev[nn++] = (char)('0' + v % 10); v /= 10; }
        for (int i = 0; i < nn; i++) num[i] = rev[nn - 1 - i];
        num[nn] = 0;
        char cand[200];
        int cn = 0;
        for (int i = 0; dir[i] && cn < (int)sizeof cand - 1; i++) cand[cn++] = dir[i];
        for (int i = 0; stem[i] && cn < (int)sizeof cand - 1; i++) cand[cn++] = stem[i];
        cand[cn++] = '-';
        for (int i = 0; i < nn && cn < (int)sizeof cand - 1; i++) cand[cn++] = num[i];
        for (int i = 0; ext[i] && cn < (int)sizeof cand - 1; i++) cand[cn++] = ext[i];
        cand[cn] = 0;
        if (fs_lookup(cand) < 0) { b_copy(path, cap, cand); return; }
    }
}

/* 决定落盘路径：dest 为空/是目录 → 目录内自动命名（*unique=1）；
 * dest 是完整文件路径 → 直接用它（覆盖）；默认目录 /home/downloads。 */
static int b_pick_dest(const char *dest, const struct br_url *u, const char *ctype,
                       char *out, int cap, int *unique)
{
    *unique = 0;
    const char *dir = 0;
    if (dest && *dest) {
        int len = 0;
        while (dest[len]) len++;
        int di = fs_lookup(dest);
        if (dest[len - 1] == '/' || (di >= 0 && fs_isdir(di) > 0)) {
            dir = dest;
        } else {
            if (b_copy(out, cap, dest) < 0) return -1;
            char pdir[160];
            if (b_dirname(out, pdir, (int)sizeof pdir) == 0 && pdir[0]) (void)b_ensure_dir(pdir);
            return 0;
        }
    } else {
        dir = BR_DL_DIR;
    }
    if (b_ensure_dir(dir) != 0) return -1;
    char name[64];
    b_sanitize_name(u->path, name, (int)sizeof name);
    if (!b_has_ext(name) && u->http) {
        int nl = 0;
        while (name[nl]) nl++;
        b_copy(name + nl, (int)sizeof name - nl, b_ext_for_ctype(ctype));
    }
    int n = 0;
    while (dir[n] && n < cap - 1) { out[n] = dir[n]; n++; }
    if (n > 0 && out[n - 1] != '/' && n < cap - 1) out[n++] = '/';
    if (b_copy(out + n, cap - n, name) < 0) return -1;
    *unique = 1;
    return 0;
}

static int b_open_dest(const char *path, int *created)
{
    *created = 0;
    int ino = fs_lookup(path);
    if (ino >= 0) {
        if (fs_isdir(ino) > 0) return -1;
        if (fs_setfile(ino, (const u8 *)"", 0) != 0) return -1;
        return ino;
    }
    ino = fs_createfile(path);
    if (ino < 0) return -1;
    *created = 1;
    return ino;
}

/* HTTP 下载：读完整响应体（已解 chunked/gzip、已跟重定向）→ 落盘；
 * 单文件上限 BR_DL_MAX（512KB），目标路径按 b_pick_dest 规则命名。 */
static int b_http_download(struct br_url *u, const char *dest, int depth)
{
    (void)depth;
    char *body = 0;
    int len = 0, st = 0;
    char ctype[48];
    ctype[0] = 0;
    int gr = b_http_get_max(u, &body, &len, &st, ctype, (int)sizeof ctype, BR_DL_MAX);
    g_browser_http_status = st;
    if (gr != 0)
        return (gr == -3) ? BR_DL_EBIG : (st ? BR_DL_EHTTP : BR_DL_ENET);
    b_copy(g_browser_content_type, (int)sizeof g_browser_content_type, ctype);

    char path[192];
    int unique = 0;
    if (b_pick_dest(dest, u, ctype, path, (int)sizeof path, &unique) != 0) {
        kfree(body);
        return BR_DL_EIO;
    }
    if (unique) b_make_unique(path, (int)sizeof path);

    int created = 0;
    int ino = b_open_dest(path, &created);
    if (ino < 0) { kfree(body); return BR_DL_EIO; }
    if (len > 0 && fs_append(ino, (const u8 *)body, (u32)len) != 0) {
        if (created) fs_unlink(path);
        kfree(body);
        return BR_DL_EIO;
    }
    kfree(body);
    b_copy(g_browser_dl_path, (int)sizeof g_browser_dl_path, path);
    g_browser_dl_size = len;
    return len;
}

/* 本地文件复制到下载目录（或指定路径） */
static int b_local_download(const struct br_url *u, const char *dest)
{
    int ino = fs_lookup(u->path);
    if (ino < 0) return BR_DL_ENOENT;
    if (fs_isdir(ino) > 0) return BR_DL_EIO;
    int size = fs_filesize(ino);
    if (size < 0) return BR_DL_EIO;
    if (size > BR_DL_MAX) return BR_DL_EBIG;
    char path[192];
    int unique = 0;
    if (b_pick_dest(dest, u, "", path, (int)sizeof path, &unique) != 0) return BR_DL_EIO;
    if (unique) b_make_unique(path, (int)sizeof path);
    int created = 0;
    int dino = b_open_dest(path, &created);
    if (dino < 0) return BR_DL_EIO;
    char buf[1024];
    int total = 0;
    while (total < size) {
        int want = size - total;
        if (want > (int)sizeof buf) want = (int)sizeof buf;
        int got = fs_readat(ino, (u32)total, (u8 *)buf, (u32)want);
        if (got <= 0) { if (created) fs_unlink(path); return BR_DL_EIO; }
        if (fs_append(dino, (const u8 *)buf, (u32)got) != 0) {
            if (created) fs_unlink(path);
            return BR_DL_EIO;
        }
        total += got;
    }
    b_copy(g_browser_dl_path, (int)sizeof g_browser_dl_path, path);
    g_browser_dl_size = total;
    return total;
}

int browser_download_to(const char *url, const char *dest)
{
    g_browser_dl_path[0] = 0;
    g_browser_dl_size = 0;
    g_browser_dl_status = 0;
    g_browser_dl_err = 0;
    g_browser_content_type[0] = 0;
    g_browser_http_status = 0;
    if (!url || !*url) {
        g_browser_dl_status = -1;
        g_browser_dl_err = BR_DL_EURL;
        return BR_DL_EURL;
    }
    struct br_url u;
    if (b_parse_url(url, &u, 0) != 0) {
        g_browser_dl_status = -1;
        g_browser_dl_err = BR_DL_EURL;
        return BR_DL_EURL;
    }
    int r = u.http ? b_http_download(&u, dest, 0) : b_local_download(&u, dest);
    if (r < 0) {
        g_browser_dl_status = -1;
        g_browser_dl_err = r;
        return r;
    }
    g_browser_dl_status = 1;
    g_browser_dl_err = 0;
    return r;
}

int browser_download(const char *url)
{
    return browser_download_to(url, 0);
}

/* 下载目录列表（供 Safari 下载面板显示） */
struct br_dl_ctx {
    struct br_dl_item *out;
    int n, max;
};
static void b_dl_cb(const struct dirent *de, int ino, void *arg)
{
    struct br_dl_ctx *c = (struct br_dl_ctx *)arg;
    if (!de || !de->inum || c->n >= c->max) return;
    if (b_streq(de->name, ".") || b_streq(de->name, "..")) return;
    if (fs_isdir(ino) > 0) return;
    b_copy(c->out[c->n].name, (int)sizeof c->out[c->n].name, de->name);
    c->out[c->n].size = fs_filesize(ino);
    c->n++;
}
int browser_downloads_list(struct br_dl_item *out, int max)
{
    if (!out || max <= 0) return 0;
    int ino = fs_lookup(BR_DL_DIR);
    if (ino < 0 || fs_isdir(ino) <= 0) return 0;
    struct br_dl_ctx c;
    c.out = out; c.n = 0; c.max = max;
    fs_list(ino, b_dl_cb, &c);
    return c.n;
}

int browser_link_is_download(const char *url)
{
    if (!url || !*url) return 0;
    int end = 0;
    while (url[end] && url[end] != '?' && url[end] != '#') end++;
    int slash = -1, dot = -1;
    for (int i = 0; i < end; i++) {
        if (url[i] == '/') { slash = i; dot = -1; }
        else if (url[i] == '.' && i > slash + 1) dot = i;
    }
    if (dot < 0) return 0;
    char ext[12];
    int n = 0;
    for (int i = dot; i < end && n < 11; i++) ext[n++] = b_lowerc(url[i]);
    ext[n] = 0;
    static const char *const dls[] = {
        ".zip", ".gz", ".tgz", ".bz2", ".xz", ".7z", ".rar", ".tar",
        ".bin", ".img", ".iso", ".pdf", ".png", ".jpg", ".jpeg", ".gif",
        ".webp", ".bmp", ".ico", ".mp3", ".wav", ".ogg", ".mp4", ".webm",
        ".mkv", ".avi", ".doc", ".docx", ".xls", ".xlsx", ".ppt", ".pptx",
        ".exe", ".deb", ".rpm", ".apk", ".elf", ".o", ".so", ".wasm", 0
    };
    for (int i = 0; dls[i]; i++) if (b_streq(ext, dls[i])) return 1;
    return 0;
}
