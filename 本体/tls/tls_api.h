/* tls_api.h —— LoongOS HTTPS/TLS 客户端接口（供 browser.c 调用） */
#ifndef LOONGOS_TLS_API_H
#define LOONGOS_TLS_API_H

#define TLS_E_OK           0
#define TLS_E_INIT        (-1)
#define TLS_E_HANDSHAKE   (-2)
#define TLS_E_VERIFY      (-3)
#define TLS_E_IO          (-4)
#define TLS_E_MEM         (-5)

extern int g_tls_active;         /* 1=当前 TLS 会话已握手成功 */
extern int g_tls_verify_result;  /* X.509 验证位图，0=通过 */
extern int g_tls_last_err;       /* 最近一次 mbedTLS 错误码（负，0=无） */
extern int g_tls_ca_count;       /* 已加载根证书数量 */
extern int g_tls_ca_embedded;    /* 内嵌根证书解析后数量（诊断） */
extern int g_tls_ca_file_bytes;  /* /home/ca.pem 读到的字节数（诊断） */
extern int g_tls_ca_parse_ret;   /* 最近一次 CA PEM 解析返回码（诊断） */
extern int g_tls_hw_rng;         /* 1=使用 virtio-rng 硬件熵 */
extern int g_tls_handshakes;     /* 累计成功 TLS 握手次数（断言确实走了加密路径） */
extern int g_tls_verified_ok;    /* 累计证书链验证通过次数 */
extern int g_tls_verify_failures;/* 累计证书验证失败次数 */
extern int g_tls_eof;            /* 当前会话对端已关闭（最近一次读遇到 EOF/close_notify） */

/* 首次调用初始化熵源/DRBG/根 CA；幂等，返回 0 成功 */
int  loongos_tls_init(void);
/* 追加 /home/ca.pem（可选，便于测试自签 CA；文件不存在则静默忽略） */
int  loongos_tls_reload_ca(void);
/* 假定 TCP 已连接到 host:port，在此连接上完成 TLS 握手 */
int  loongos_tls_open(const char *host, int port, int timeout_ms);
/* 发送/接收应用数据（自动分片与重试） */
int  loongos_tls_write(const void *buf, int len);
int  loongos_tls_read(void *buf, int len, int timeout_ms);
/* 关闭并释放会话上下文（保留 CA/DRBG 供下次复用） */
void loongos_tls_close(void);

#endif /* LOONGOS_TLS_API_H */
