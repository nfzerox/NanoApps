/*
 * netd_tls.h — TLS client sessions for netd (Mbed TLS, see port/netd_mbedtls_config.h).
 * Reached through the tls_* entries of hb_net_api_t; UI task only.
 */
#ifndef NETD_TLS_H
#define NETD_TLS_H

#include <stdint.h>
#include "hb_net.h"

/* The roots netd trusts: DER, generated into tls_roots.c by tools/gen_tls_roots.py. */
typedef struct {
    const unsigned char *der;
    unsigned             len;
} netd_tls_root_t;
extern const netd_tls_root_t netd_tls_roots[];
extern const unsigned        netd_tls_root_count;

/* The resident's host callbacks (clock, entropy); set by netd's entry point. */
void netd_tls_set_host(const hb_netd_host_t *host);

int  netd_tls_open(int sock, const char *host);
int  netd_tls_handshake(int tls);
int  netd_tls_send(int tls, const void *buf, uint32_t len);
int  netd_tls_recv(int tls, void *buf, uint32_t len);
int  netd_tls_close(int tls);
int  netd_tls_info(int tls, hb_tls_info_t *out);
void netd_tls_close_all(void);

#endif
