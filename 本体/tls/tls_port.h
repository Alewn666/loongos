/* tls_port.h —— mbedTLS 与 LoongOS 内核的桥接接口 */
#ifndef LOONGOS_TLS_PORT_H
#define LOONGOS_TLS_PORT_H

#include <stddef.h>

/* mbedTLS 平台宏直连 mm.c：calloc 清零，free 校验 magic */
void *loongos_tls_calloc(size_t n, size_t size);
void  loongos_tls_free(void *p);

/* 熵源：优先 virtio-rng，回退单调计数器 + 网络时序混合 */
int   loongos_tls_entropy(void *data, unsigned char *out, size_t len, size_t *olen);
/* 1=探测到 virtio-rng 硬件随机数设备 */
int   loongos_tls_has_hw_rng(void);

#endif /* LOONGOS_TLS_PORT_H */
