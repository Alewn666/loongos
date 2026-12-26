/* ============================================================================
 * tls_api.c —— LoongOS HTTPS/TLS 1.2 客户端（mbedTLS 3.6.4）
 *
 * 与 browser.c 的分工：
 *   - browser.c 负责 URL 解析、连接 TCP、拼 HTTP 请求与解析响应；
 *   - 本模块在已建立的 TCP 连接上完成 TLS 握手、加密收发与证书链验证；
 *   - BIO 回调直接调用 tcp.c 的 tcp_send/tcp_recv，不另开 socket 抽象。
 * 全部大对象（SSL context/config/DRBG/entropy/CA 链）分配在 8MB 堆，
 * .bss 只占一个 8 字节指针与几个状态 int。
 * ==========================================================================*/
#include "loongos.h"
#include "mm.h"
#include "fs.h"
#include "browser.h"
#include "vfs.h"
#include "tls_api.h"
#include "tls_port.h"
#include "certs/root_ca.h"

#include "mbedtls/build_info.h"
#include "mbedtls/entropy.h"
#include "mbedtls/ctr_drbg.h"
#include "mbedtls/x509_crt.h"
#include "mbedtls/ssl.h"
#include "mbedtls/ssl_ciphersuites.h"
#include "mbedtls/net_sockets.h"   /* 仅取 MBEDTLS_ERR_NET_* 错误码，不链接 socket 实现 */
#include "mbedtls/error.h"

typedef unsigned long  u64;
typedef unsigned int   u32;
typedef unsigned char  u8;

static inline u64 cnt_now(void)
{
    u64 v; __asm__ volatile("mrs %0, cntpct_el0" : "=r"(v)); return v;
}
static inline u64 cnt_freq(void)
{
    u64 v; __asm__ volatile("mrs %0, cntfrq_el0" : "=r"(v)); return v;
}

int g_tls_active;
int g_tls_verify_result;
int g_tls_last_err;
int g_tls_ca_count;
int g_tls_ca_embedded;
int g_tls_ca_file_bytes;
int g_tls_ca_parse_ret;
int g_tls_hw_rng;
int g_tls_handshakes;
int g_tls_verified_ok;
int g_tls_verify_failures;
int g_tls_eof;

struct tls_state {
    mbedtls_entropy_context  entropy;
    mbedtls_ctr_drbg_context drbg;
    mbedtls_x509_crt         ca;
    mbedtls_ssl_config       conf;
    mbedtls_ssl_context      ssl;
    int                      conf_ok;
    int                      ssl_ok;
};
static struct tls_state *g_tls;   /* 唯一大静态占用：指针 */

#define TLS_HANDSHAKE_MS 8000
static u64 g_deadline;

/* ---- BIO：直连 tcp.c，按 MSS 分片、受总超时约束 ---- */
static int bio_send(void *ctx, const unsigned char *buf, size_t len)
{
    (void)ctx;
    size_t off = 0;
    while (off < len) {
        if (cnt_now() > g_deadline) return MBEDTLS_ERR_NET_SEND_FAILED;
        int chunk = (int)(len - off);
        if (chunk > 1460) chunk = 1460;
        int n = tcp_send(buf + off, chunk);
        if (n <= 0) return MBEDTLS_ERR_NET_SEND_FAILED;
        off += (size_t)n;
    }
    return (int)len;
}

static int bio_recv(void *ctx, unsigned char *buf, size_t len)
{
    (void)ctx;
    u64 now = cnt_now();
    /* 到达本次读的总时限：交给 mbedtls 以 WANT_READ 保持可恢复状态，
       由外层 loongos_tls_read 统一判断超时（不能返回硬错误毒化状态机）。 */
    if (now > g_deadline) return MBEDTLS_ERR_SSL_WANT_READ;
    u64 freq = cnt_freq();
    int ms = (int)((g_deadline - now) * 1000ull / freq);
    if (ms < 50) ms = 50;
    if (ms > 1200) ms = 1200;
    int n = tcp_recv(buf, (int)len, ms);
    if (n == 0) {
        /* 对端 FIN 且无剩余数据：向 mbedTLS 明确报告 EOF（而非超时） */
        int ts = tcp_state();
        if (ts == 0 || ts == 6) return MBEDTLS_ERR_SSL_CONN_EOF;  /* CLOSED / CLOSE_WAIT */
        return MBEDTLS_ERR_SSL_WANT_READ;
    }
    if (n < 0) return MBEDTLS_ERR_NET_RECV_FAILED;
    return n;
}

static int ca_count(void)
{
    int n = 0;
    if (!g_tls) return 0;
    for (mbedtls_x509_crt *c = &g_tls->ca; c; c = c->next) n++;
    return n;
}

/* 追加 /home/ca.pem（测试自签 CA 用；不存在或为空时静默返回） */
int loongos_tls_reload_ca(void)
{
    if (!g_tls) return TLS_E_INIT;
    char *buf = (char *)kmalloc(4097);
    if (!buf) return TLS_E_MEM;
    /* /home/ca.pem 在内在 RAM 盘（fs.c），不是 VFS 伪文件 */
    int ino = fs_lookup("/home/ca.pem");
    int n = ino >= 0 ? fs_readfile(ino, (u8 *)buf, 4096) : -1;
    g_tls_ca_file_bytes = n;
    if (n <= 0) { kfree(buf); return 0; }
    buf[n] = 0;
    /* 只取 PEM 段，忽略可能混入的其它文本 */
    const char *pem = buf;
    while (*pem && *pem != '-') pem++;
    if (*pem)
        g_tls_ca_parse_ret = mbedtls_x509_crt_parse(&g_tls->ca, (const unsigned char *)pem,
                                                    (size_t)(buf + n - pem) + 1);
    kfree(buf);
    g_tls_ca_count = ca_count();
    return 0;
}

int loongos_tls_init(void)
{
    if (g_tls && g_tls->conf_ok) return 0;
    if (!g_tls) {
        g_tls = (struct tls_state *)kzalloc(sizeof *g_tls);
        if (!g_tls) return TLS_E_MEM;
    }
    mbedtls_entropy_init(&g_tls->entropy);
    mbedtls_ctr_drbg_init(&g_tls->drbg);
    mbedtls_x509_crt_init(&g_tls->ca);
    mbedtls_ssl_config_init(&g_tls->conf);
    mbedtls_ssl_init(&g_tls->ssl);
    g_tls->ssl_ok = 0;

    if (mbedtls_entropy_add_source(&g_tls->entropy, loongos_tls_entropy, 0, 32,
                                   MBEDTLS_ENTROPY_SOURCE_STRONG) != 0)
        return TLS_E_INIT;
    g_tls_hw_rng = loongos_tls_has_hw_rng();
    g_tls_ca_count = 0;

    int r = mbedtls_ctr_drbg_seed(&g_tls->drbg, mbedtls_entropy_func, &g_tls->entropy, 0, 0);
    if (r != 0) { g_tls_last_err = r; return TLS_E_INIT; }

    /* 内嵌 13 个主流系统根 CA（.rodata）；个别不受支持的旧根会被 mbedTLS 跳过 */
    g_tls_ca_parse_ret = mbedtls_x509_crt_parse(&g_tls->ca, (const unsigned char *)loongos_root_ca_pem,
                                                sizeof loongos_root_ca_pem);
    g_tls_ca_embedded = ca_count();
    g_tls_ca_count = g_tls_ca_embedded;
    (void)loongos_tls_reload_ca();

    r = mbedtls_ssl_config_defaults(&g_tls->conf, MBEDTLS_SSL_IS_CLIENT,
                                    MBEDTLS_SSL_TRANSPORT_STREAM, MBEDTLS_SSL_PRESET_DEFAULT);
    if (r != 0) { g_tls_last_err = r; return TLS_E_INIT; }
    mbedtls_ssl_conf_authmode(&g_tls->conf, MBEDTLS_SSL_VERIFY_REQUIRED);
    mbedtls_ssl_conf_ca_chain(&g_tls->conf, &g_tls->ca, 0);
    mbedtls_ssl_conf_rng(&g_tls->conf, mbedtls_ctr_drbg_random, &g_tls->drbg);
    mbedtls_ssl_conf_min_version(&g_tls->conf, MBEDTLS_SSL_MAJOR_VERSION_3,
                                 MBEDTLS_SSL_MINOR_VERSION_3);  /* TLS 1.2 */
    mbedtls_ssl_conf_max_version(&g_tls->conf, MBEDTLS_SSL_MAJOR_VERSION_3,
                                 MBEDTLS_SSL_MINOR_VERSION_3);  /* 仅 TLS 1.2 */
    g_tls->conf_ok = 1;
    return 0;
}

int loongos_tls_open(const char *host, int port, int timeout_ms)
{
    (void)port;
    int r = loongos_tls_init();
    if (r != 0) return r;
    if (timeout_ms < 1000) timeout_ms = TLS_HANDSHAKE_MS;
    g_deadline = cnt_now() + cnt_freq() * (u64)timeout_ms / 1000ull;
    g_tls_last_err = 0;
    g_tls_verify_result = 0;
    g_tls_eof = 0;
    g_tls_active = 0;

    if (g_tls->ssl_ok) { mbedtls_ssl_free(&g_tls->ssl); mbedtls_ssl_init(&g_tls->ssl); }
    r = mbedtls_ssl_setup(&g_tls->ssl, &g_tls->conf);
    if (r != 0) { g_tls_last_err = r; return TLS_E_MEM; }
    g_tls->ssl_ok = 1;

    r = mbedtls_ssl_set_hostname(&g_tls->ssl, host);
    if (r != 0) { g_tls_last_err = r; return TLS_E_MEM; }
    mbedtls_ssl_set_bio(&g_tls->ssl, 0, bio_send, bio_recv, 0);

    for (;;) {
        r = mbedtls_ssl_handshake(&g_tls->ssl);
        if (r == 0) break;
        if (r != MBEDTLS_ERR_SSL_WANT_READ && r != MBEDTLS_ERR_SSL_WANT_WRITE) {
            g_tls_last_err = r;
            g_tls_verify_result = mbedtls_ssl_get_verify_result(&g_tls->ssl);
            if (r == MBEDTLS_ERR_X509_CERT_VERIFY_FAILED) g_tls_verify_failures++;
            mbedtls_ssl_free(&g_tls->ssl);
            g_tls->ssl_ok = 0;
            return (r == MBEDTLS_ERR_X509_CERT_VERIFY_FAILED) ? TLS_E_VERIFY : TLS_E_HANDSHAKE;
        }
        if (cnt_now() > g_deadline) {
            g_tls_last_err = MBEDTLS_ERR_SSL_TIMEOUT;
            mbedtls_ssl_free(&g_tls->ssl);
            g_tls->ssl_ok = 0;
            return TLS_E_HANDSHAKE;
        }
    }
    g_tls_verify_result = mbedtls_ssl_get_verify_result(&g_tls->ssl);
    if (g_tls_verify_result != 0) {
        g_tls_verify_failures++;
        g_tls_last_err = MBEDTLS_ERR_X509_CERT_VERIFY_FAILED;
        mbedtls_ssl_free(&g_tls->ssl);
        g_tls->ssl_ok = 0;
        return TLS_E_VERIFY;
    }
    g_tls_handshakes++;
    g_tls_verified_ok++;
    g_tls_active = 1;
    return TLS_E_OK;
}

int loongos_tls_write(const void *buf, int len)
{
    if (!g_tls_active || !g_tls || !g_tls->ssl_ok || len <= 0) return TLS_E_IO;
    g_deadline = cnt_now() + cnt_freq() * (u64)3000ull / 1000ull;
    const u8 *p = (const u8 *)buf;
    int done = 0;
    while (done < len) {
        int r = mbedtls_ssl_write(&g_tls->ssl, p + done, (size_t)(len - done));
        if (r > 0) { done += r; continue; }
        if (r == MBEDTLS_ERR_SSL_WANT_READ || r == MBEDTLS_ERR_SSL_WANT_WRITE) {
            if (cnt_now() > g_deadline) { g_tls_last_err = MBEDTLS_ERR_SSL_TIMEOUT; return TLS_E_IO; }
            continue;
        }
        g_tls_last_err = r;
        return TLS_E_IO;
    }
    return done;
}

int loongos_tls_read(void *buf, int len, int timeout_ms)
{
    if (!g_tls_active || !g_tls || !g_tls->ssl_ok || len <= 0) return TLS_E_IO;
    g_deadline = cnt_now() + cnt_freq() * (u64)(timeout_ms < 50 ? 50 : timeout_ms) / 1000ull;
    for (;;) {
        int r = mbedtls_ssl_read(&g_tls->ssl, (unsigned char *)buf, (size_t)len);
        if (r > 0) return r;
        if (r == 0 || r == MBEDTLS_ERR_SSL_CONN_EOF) { g_tls_eof = 1; return 0; }  /* 对端关闭 */
        if (r == MBEDTLS_ERR_SSL_WANT_READ || r == MBEDTLS_ERR_SSL_WANT_WRITE) {
            if (cnt_now() > g_deadline) return 0;     /* 超时等价 tcp_recv=0 */
            continue;
        }
        if (r == MBEDTLS_ERR_SSL_PEER_CLOSE_NOTIFY) { g_tls_eof = 1; return 0; }
        g_tls_last_err = r;
        return -1;
    }
}

void loongos_tls_close(void)
{
    g_tls_active = 0;
    if (g_tls && g_tls->ssl_ok) {
        mbedtls_ssl_free(&g_tls->ssl);
        g_tls->ssl_ok = 0;
    }
}
