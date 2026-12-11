/* The few libc functions lwIP needs beyond sdk/freestanding (force-included). */
#ifndef NETD_LIBC_H
#define NETD_LIBC_H

#include <stddef.h>

int   atoi(const char *s);
char *strncpy(char *dst, const char *src, size_t n);
char *strstr(const char *hay, const char *needle);

/* Mbed TLS platform hooks (see netd_mbedtls_config.h). */
int   netd_snprintf(char *s, size_t n, const char *fmt, ...);
void  netd_abort(int status);
int   netd_fprintf(void *stream, const char *fmt, ...);
long long netd_time(long long *t);   /* Unix seconds from the iPod's clock, 0 if unset */
#define stderr ((void *)0)

#endif
