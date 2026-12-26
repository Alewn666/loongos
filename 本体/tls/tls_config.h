/* ============================================================================
 * tls_config.h —— LoongOS 裸机 mbedTLS 3.6.4 精简配置
 *
 * 目标：TLS 1.2 + TLS 1.3 客户端、X.509 证书链验证、ECDHE_RSA / ECDHE_ECDSA、
 *       P-256/P-384、AES-GCM / ChaCha20-Poly1305、PEM 根证书。
 * 约束：
 *   - 无 libc / stdio / time / 文件系统：全部平台函数映射到内核 kmalloc/串口；
 *   - 动态内存走 mm.c 的 8MB 堆（不占内核 .bss 预算）；
 *   - AES 表放 .rodata（MBEDTLS_AES_ROM_TABLES），不占 .bss；
 *   - 熵源由 tls_port.c 提供（virtio-rng 优先 + 单调计数器混合）。
 * ==========================================================================*/
#ifndef LOONGOS_TLS_CONFIG_H
#define LOONGOS_TLS_CONFIG_H

#define MBEDTLS_CONFIG_VERSION 0x03040000
#include "tls_port.h"

/* ---- 系统支持：无 libc，无时间/文件系统 ---- */
#define MBEDTLS_HAVE_ASM
#define MBEDTLS_NO_UDBL_DIVISION

#define MBEDTLS_PLATFORM_C
#define MBEDTLS_PLATFORM_MEMORY
#define MBEDTLS_PLATFORM_NO_STD_FUNCTIONS
#define MBEDTLS_PLATFORM_STD_MEM_HDR <stddef.h>
/* 宏直连内核分配器，省掉函数指针全局变量（不占 .bss） */
#define MBEDTLS_PLATFORM_CALLOC_MACRO   loongos_tls_calloc
#define MBEDTLS_PLATFORM_FREE_MACRO     loongos_tls_free
#define MBEDTLS_PLATFORM_EXIT_MACRO(x)  ((void)(x))
#define MBEDTLS_PLATFORM_PRINTF_MACRO(...) ((void)0)
#define MBEDTLS_PLATFORM_FPRINTF_MACRO(...) ((void)0)
#define MBEDTLS_PLATFORM_SNPRINTF_MACRO(...) (0)
#define MBEDTLS_PLATFORM_VSNPRINTF_MACRO(...) (0)
#define MBEDTLS_PLATFORM_SETBUF_MACRO(...) ((void)0)
#define MBEDTLS_PLATFORM_FPUTS_MACRO(...) (0)
#define MBEDTLS_PLATFORM_STD_EXIT_SUCCESS 0
#define MBEDTLS_PLATFORM_STD_EXIT_FAILURE 1

/* ---- 内存/缓冲参数 ---- */
#define MBEDTLS_MPI_MAX_SIZE            512
#define MBEDTLS_MPI_WINDOW_SIZE         6
#define MBEDTLS_ECP_MAX_BITS            384
#define MBEDTLS_ECP_WINDOW_SIZE         4
#define MBEDTLS_ECP_FIXED_POINT_OPTIM   0
#define MBEDTLS_SSL_IN_CONTENT_LEN      16384   /* TLS 1.2 记录最大明文 16KB，许多大站单条 record 就是 16KB */
#define MBEDTLS_SSL_OUT_CONTENT_LEN     4096

/* ---- TLS 协议 ---- */
#define MBEDTLS_SSL_CLI_C
#define MBEDTLS_SSL_TLS_C
#define MBEDTLS_SSL_PROTO_TLS1_2
#define MBEDTLS_SSL_SERVER_NAME_INDICATION
#define MBEDTLS_SSL_ALL_ALERT_MESSAGES
#define MBEDTLS_SSL_KEEP_PEER_CERTIFICATE

/* ---- 密钥交换 ---- */
#define MBEDTLS_KEY_EXCHANGE_ECDHE_RSA_ENABLED
#define MBEDTLS_KEY_EXCHANGE_ECDHE_ECDSA_ENABLED

/* ---- 椭圆曲线 / 公钥 ---- */
#define MBEDTLS_BIGNUM_C
#define MBEDTLS_ECP_C
#define MBEDTLS_ECDH_C
#define MBEDTLS_ECP_DP_SECP256R1_ENABLED
#define MBEDTLS_ECP_DP_SECP384R1_ENABLED
#define MBEDTLS_ECP_NIST_OPTIM
#define MBEDTLS_ECDSA_C
#define MBEDTLS_RSA_C
#define MBEDTLS_PK_C
#define MBEDTLS_PK_PARSE_C
#define MBEDTLS_PKCS1_V15

/* ---- 对称密码 / 哈希 ---- */
#define MBEDTLS_CIPHER_C
#define MBEDTLS_AES_C
#define MBEDTLS_AES_ROM_TABLES
#define MBEDTLS_GCM_C
/* TLS 1.2 下 Cloudflare/部分站点只提供 ChaCha20-Poly1305（ECDSA 证书） */
#define MBEDTLS_CHACHA20_C
#define MBEDTLS_POLY1305_C
#define MBEDTLS_CHACHAPOLY_C
#define MBEDTLS_MD_C
#define MBEDTLS_SHA1_C
#define MBEDTLS_SHA256_C
#define MBEDTLS_SHA384_C
#define MBEDTLS_SHA512_C

/* ---- 随机数 ---- */
#define MBEDTLS_CTR_DRBG_C
#define MBEDTLS_ENTROPY_C
#define MBEDTLS_ENTROPY_FORCE_SHA256
#define MBEDTLS_NO_DEFAULT_ENTROPY_SOURCES

/* ---- ASN.1 / PEM / X.509 ---- */
#define MBEDTLS_ASN1_PARSE_C
#define MBEDTLS_BASE64_C
#define MBEDTLS_PEM_PARSE_C
#define MBEDTLS_OID_C
#define MBEDTLS_X509_USE_C
#define MBEDTLS_X509_CRT_PARSE_C

#endif /* LOONGOS_TLS_CONFIG_H */
