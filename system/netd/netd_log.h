/*
 * netd_log.h — netd's diagnostic event log: forwarded to the resident trace ring
 * (read with `./start trace`) and kept in a small ring the status API exposes.
 */
#ifndef NETD_LOG_H
#define NETD_LOG_H

#include <stdint.h>

void netd_log(const char *tag, uint32_t a, uint32_t b);
#define NETD_LOG(tag, a, b) netd_log((tag), (uint32_t)(a), (uint32_t)(b))

#endif
