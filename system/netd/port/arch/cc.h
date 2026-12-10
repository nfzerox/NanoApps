/*
 * arch/cc.h — compiler/platform definitions for lwIP on the iPod nano 7G
 * (ARM Cortex-A8, little endian, freestanding GCC build).
 */
#ifndef NETD_ARCH_CC_H
#define NETD_ARCH_CC_H

#include <stdint.h>
#include <stddef.h>

#define BYTE_ORDER LITTLE_ENDIAN

/* No hosted libc: lwIP supplies its own errno values (LWIP_PROVIDE_ERRNO) and
 * socket errors are reported through netd's API, not a libc errno. */
#define LWIP_NO_INTTYPES_H 1
#define LWIP_NO_LIMITS_H   0
#define LWIP_NO_CTYPE_H    1
#define LWIP_NO_UNISTD_H   1

#define X8_F  "02x"
#define U16_F "u"
#define S16_F "d"
#define X16_F "x"
#define U32_F "lu"
#define S32_F "ld"
#define X32_F "lx"
#define SZT_F "u"

/* Socket errors: lwIP stores them here; the netd API reads them back on the
 * calling thread right after each call (apps call sockets from one UI task). */
extern int netd_errno;
#define errno netd_errno

void netd_assert_failed(const char *msg, int line, const char *file);
#define LWIP_PLATFORM_DIAG(x)   do { } while (0)
#define LWIP_PLATFORM_ASSERT(x) netd_assert_failed((x), __LINE__, __FILE__)

#endif
