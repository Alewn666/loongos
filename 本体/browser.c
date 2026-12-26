/* ============================================================================
 * browser.c —— LoongOS Safari 浏览器内核（HTTP + 轻量 HTML + 本地文件/目录）
 * ----------------------------------------------------------------------------
 * 「可用水准」的边界（诚实说明）：
 *   - 支持 http://host[:port]/path（含 DNS A 记录、HTTP/1.0 GET、200 响应）、
 *     file:// 与 /path 本地文件/目录；不支持 HTTPS / JS / CSS / 图片下载 / Cookie。
 *   - HTML 只解析正文：标题、段落、换行、标题 h1..h3、列表 li、超链接 a[href]、
 *     img[alt]、注释与 script/style/head 跳过；UTF-8 中文原样走点阵字库。
 *   - 链接是一行一个的可点区域（命中后由 macdesktop.c 压历史并重新导航），
 *     相对链接按当前页面 base 解析；HTTP 页面里的本地路径按当前 host 解析。
 *   - 单页上限 64KB，动态 kmalloc，不占内核 BSS；g_safari_buf 仍保留 4096B
 *     供既有桌面测试符号读取。
 * ==========================================================================*/
#include "loongos.h"
#include "mm.h"
#include "gfx_draw.h"
#include "browser.h"
#include "fs.h"
#include "vfs.h"
#include "path.h"

/* ---- 对外状态（g_safari_buf / g_safari_len 兼容旧桌面测试符号） ---- */
char g_safari_buf[BR_BUF_MAX];
int  g_safari_len;
char g_browser_url[BR_URL_MAX];
char g_browser_title[BR_TITLE_MAX];
int  g_browser_err;
int  g_browser_mode;
int  g_browser_loading;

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

struct br_url {
    int  http;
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

    u->http = 1; u->port = 80;
    if (b_starti(s, "http://")) {
        s += 7;
    } else if (b_starti(s, "file://")) {
        s += 7; u->http = 0;
    } else if (*s == '/') {
        /* 以 / 开头：HTTP 页面上是「主机根相对路径」，本地页面才是文件系统绝对路径 */
        if (base && base->http) {
            u->http = 1;
            b_copy(u->host, (int)sizeof u->host, base->host);
            u->port = base->port;
            if (b_copy(u->path, (int)sizeof u->path, s) < 0) return -1;
            goto path_done;
        } else u->http = 0;
    } else if (b_starti(s, "https://") || s[0] == ':' || b_streq(s, "about:blank")) {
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
            /* 形如 "page2.html" 或 "dir/page.html"：相对当前页面目录 */
            u->http = 1;
            b_copy(u->host, (int)sizeof u->host, base->host);
            u->port = base->port;
            const char *bp = base->path;
            int n = 0;
            while (bp[n] && n < 110) { u->path[n] = bp[n]; n++; }
            if (n > 0 && u->path[n - 1] != '/') u->path[n++] = '/';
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
            const char *bp = (base && !base->http) ? base->path : "/home/";
            char tmp[192];
            int n = 0;
            while (bp[n] && n < 150) { tmp[n] = bp[n]; n++; }
            if (n > 0 && tmp[n - 1] != '/') tmp[n++] = '/';
            int q = 0; while (u->path[q] && n + q < 180) { tmp[n + q] = u->path[q]; q++; }
            tmp[n + q] = 0;
            if (b_copy(u->path, (int)sizeof u->path, tmp) < 0) return -1;
        }
    }
path_done:
    /* 控制字符 / 空白拒绝 */
    for (const char *p = u->path; *p; p++)
        if ((unsigned char)*p < 32 || *p == ' ') return -1;
    return 0;
}

static void b_format_url(const struct br_url *u, char *out, int cap)
{
    if (u->http) {
        int n = 0;
        const char *pre = "http://";
        while (*pre && n < cap - 1) out[n++] = *pre++;
        n += b_copy(out + n, cap - n, u->host);
        if (out[n] == 0 && u->port != 80 && n + 8 < cap) {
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

/* ---- HTTP GET（复用 tcp.c；HTTP/1.0 + 短首段，避开 SLIRP 首段 >64B 偶发丢 ACK） ---- */
static int b_http_get(const struct br_url *u, char **body, int *len)
{
    u32 ip = 0;
    if (net_dns_resolve(u->host, &ip) != 0) return -1;
    for (int attempt = 0; attempt < 2; attempt++) {
        tcp_close();
        int r = tcp_connect(ip, (unsigned short)u->port, 4000);
        if (r != 0) continue;

        char req[256];
        int n = 0;
        const char *pre = "GET ", *mid = " HTTP/1.0\r\n";
        for (const char *p = pre; *p; p++) { if (n >= 200) break; req[n++] = *p; }
        for (const char *p = u->path; *p; p++) { if (n >= 200) break; req[n++] = *p; }
        for (const char *p = mid; *p; p++) { if (n >= 200) break; req[n++] = *p; }
        req[n] = 0;
        (void)tcp_send(req, n);          /* 首段通常 <= 64B */
        /* HTTP/1.0 不强制 Host，但带 Host 对虚拟主机友好；作为第二段单独发 */
        const char *hp = "Host: ";
        char hreq[128];
        int hn = 0;
        for (const char *p = hp; *p; p++) hreq[hn++] = *p;
        hn += b_copy(hreq + hn, 96, u->host);
        hreq[hn++] = '\r'; hreq[hn++] = '\n'; hreq[hn++] = '\r'; hreq[hn++] = '\n';
        (void)tcp_send(hreq, hn);

        int cap = 4096;
        char *buf = (char *)kmalloc((u32)cap + 1);
        if (!buf) { tcp_close(); continue; }
        int total = 0;
        char chunk[1024];
        for (int tries = 0; tries < 80; tries++) {
            int got = tcp_recv(chunk, sizeof chunk, 800);
            if (got <= 0) break;
            if (total + got > cap) {
                int ncap = cap * 2;
                if (ncap > BR_PAGE_MAX) { kfree(buf); buf = 0; total = 0; break; }
                char *nb = (char *)kmalloc((u32)ncap + 1);
                if (!nb) { kfree(buf); buf = 0; total = 0; break; }
                for (int i = 0; i < total; i++) nb[i] = buf[i];
                kfree(buf); buf = nb; cap = ncap;
            }
            for (int i = 0; i < got; i++) buf[total + i] = chunk[i];
            total += got;
        }
        tcp_close();
        if (total <= 0 || !buf) { if (buf) kfree(buf); continue; }

        int body_off = -1;
        for (int i = 0; i + 3 < total; i++) {
            if (buf[i] == '\r' && buf[i+1] == '\n' && buf[i+2] == '\r' && buf[i+3] == '\n') {
                body_off = i + 4; break;
            }
        }
        if (body_off < 0) {
            for (int i = 0; i + 1 < total; i++) {
                if (buf[i] == '\n' && buf[i+1] == '\n') { body_off = i + 2; break; }
            }
        }
        /* 状态行必须 2xx */
        int ok = 0;
        if (body_off > 0 && body_off + 8 <= total &&
            buf[0] == 'H' && buf[1] == 'T' && buf[2] == 'T' && buf[3] == 'P' &&
            buf[9] == '2') ok = 1;
        if (!ok || body_off < 0) { kfree(buf); continue; }
        int blen = total - body_off;
        for (int i = 0; i < blen; i++) buf[i] = buf[body_off + i];
        buf[blen] = 0;
        *body = buf; *len = blen;
        return 0;
    }
    return -1;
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

static int b_load_local(const struct br_url *u)
{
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
        int n = fs_readfile(ino, (u8 *)g_safari_buf, BR_BUF_MAX - 1);
        if (n < 0) { g_browser_err = 2; return -1; }
        g_safari_buf[n] = 0;
        g_safari_len = n;
        return 0;
    }
    struct vstat st;
    if (vfs_stat_path(u->path, &st) != 0) { g_browser_err = 1; return -1; }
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
    int n = vfs_read_path(u->path, (u8 *)g_safari_buf, BR_BUF_MAX - 1);
    if (n < 0) { g_browser_err = 2; return -1; }
    g_safari_buf[n] = 0;
    g_safari_len = n;
    return 0;
}

/* ---- 轻量 HTML 解析 ---- */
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
        if (ci >= BR_LINE_CHARS - 1) {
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
        if (ci >= BR_LINE_CHARS - 1) b_line_flush(cur, &ci, 0, 0, 0);
        cur[ci++] = ch;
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
    if (b_parse_url(input, &u, &base) != 0) { g_browser_err = 4; return -1; }
    b_format_url(&u, g_browser_url, BR_URL_MAX);
    g_browser_mode = u.http;
    g_browser_err = 0;
    g_browser_loading = 1;
    g_scroll = 0;
    g_lines_n = 0; g_links_n = 0;
    g_browser_title[0] = 0;

    char *raw = g_safari_buf;
    int len = 0, is_html = 0, owned = 0;
    if (!u.http) { g_safari_buf[0] = 0; g_safari_len = 0; }
    if (u.http) {
        if (b_http_get(&u, &raw, &len) != 0) { g_browser_err = 3; g_browser_loading = 0; return -1; }
        owned = 1;
        is_html = 1;                   /* HTTP 响应当 HTML 解析（纯文本也能正常显示） */
    } else {
        int dr = b_load_local(&u);
        if (dr < 0) { g_browser_loading = 0; return -1; }
        if (dr == 1) {                 /* 目录：已填好 g_lines/g_links */
            g_browser_loading = 0;
            b_copy(g_browser_title, BR_TITLE_MAX, g_browser_url);
            return 0;
        }
        raw = g_safari_buf; len = g_safari_len;
        /* 含 <html / <tag> 特征才按 HTML 解析，纯文件保持原样 */
        for (int i = 0; i + 5 < len && i < 256; i++) {
            if (raw[i] == '<' && (b_starti(raw + i + 1, "html") ||
                b_starti(raw + i + 1, "head") || b_starti(raw + i + 1, "body") ||
                b_starti(raw + i + 1, "title") || b_starti(raw + i + 1, "a "))) {
                is_html = 1; break;
            }
        }
    }
    if (len > BR_PAGE_MAX) { if (owned) kfree(raw); g_browser_err = 5; g_browser_loading = 0; return -1; }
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
    int max = g_lines_n - 8;
    if (max < 0) max = 0;
    if (g_scroll > max) g_scroll = max;
}
int browser_line_count(void) { return g_lines_n; }
int browser_link_count(void) { return g_links_n; }

/* ---- 正文绘制：沿用 Safari 原有坐标系（正文从 c.y+104 起，18px 行距） ---- */
int browser_content_draw(struct gfx_rect c)
{
    int maxw = c.w - 80;
    int maxb = maxw / 8; if (maxb < 8) maxb = 8; if (maxb > BR_LINE_CHARS - 1) maxb = BR_LINE_CHARS - 1;
    int bottom = c.y + c.h - 18;
    for (int i = g_scroll; i < g_lines_n; i++) {
        int yy = c.y + 104 + (i - g_scroll) * 18;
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

int browser_content_click(struct gfx_rect c, int x, int y, char *out, int cap)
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
