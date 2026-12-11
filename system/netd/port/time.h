/* Mbed TLS includes <time.h> when MBEDTLS_HAVE_TIME is set; netd has no libc clock
 * (see netd_time() in netd_tls.c), only the type is needed. */
#ifndef NETD_TIME_H
#define NETD_TIME_H
typedef long long time_t;
#endif
