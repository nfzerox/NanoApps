/* Freestanding atoi/strncpy for lwIP (netif names, service ports, DNS names). */
#include "netd_libc.h"
#include "../netd_log.h"

int atoi(const char *s)
{
    int sign = 1;
    int v = 0;
    while (*s == ' ' || *s == '\t' || *s == '\n' || *s == '\r' || *s == '\f' || *s == '\v')
        s++;
    if (*s == '-' || *s == '+')
        sign = (*s++ == '-') ? -1 : 1;
    while (*s >= '0' && *s <= '9') {
        int d = *s++ - '0';
        if (v > (0x7fffffff - d) / 10)
            return sign > 0 ? 0x7fffffff : (int)0x80000000;   /* saturate */
        v = v * 10 + d;
    }
    return sign * v;
}

char *strncpy(char *dst, const char *src, size_t n)
{
    size_t i = 0;
    for (; i < n && src[i]; i++)
        dst[i] = src[i];
    for (; i < n; i++)
        dst[i] = 0;
    return dst;
}

/* Mbed TLS formats text only for diagnostics (DN strings, OID names) that netd never
 * asks for; an empty string is a safe answer. */
int netd_snprintf(char *s, size_t n, const char *fmt, ...)
{
    (void)fmt;
    if (s && n)
        s[0] = 0;
    return 0;
}

/* Reached only if Mbed TLS decides to exit(): park this call instead of returning
 * into a state the library considers impossible. */
void netd_abort(int status)
{
    netd_log("TLSEXIT ", (uint32_t)status, (uint32_t)(uintptr_t)__builtin_return_address(0));
    for (;;) { }
}

int netd_fprintf(void *stream, const char *fmt, ...)
{
    (void)stream; (void)fmt;
    return 0;
}

char *strstr(const char *hay, const char *needle)
{
    size_t n = 0;
    while (needle[n]) n++;
    if (!n)
        return (char *)hay;
    for (; *hay; hay++) {
        size_t i = 0;
        while (i < n && hay[i] == needle[i]) i++;
        if (i == n)
            return (char *)hay;
    }
    return 0;
}
