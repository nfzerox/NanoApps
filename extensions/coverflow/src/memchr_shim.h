/*
 * compat/memchr_shim.h — Minimal freestanding memchr supplement for NanoApps SDK.
 * Passed via -include compat/memchr_shim.h when building coverflow.hbapp so
 * apps/coverflow_popup/track_window.c compiles verbatim under -ffreestanding -nostdlib
 * without modifying NanoApps SDK or apps/.
 */
#ifndef GEMINI_CF_COMPAT_MEMCHR_SHIM_H
#define GEMINI_CF_COMPAT_MEMCHR_SHIM_H

#include <stddef.h>

static inline void *memchr(const void *s, int c, size_t n)
{
    const unsigned char *p = (const unsigned char *)s;
    unsigned char want = (unsigned char)c;
    for (size_t i = 0; i < n; i++) {
        if (p[i] == want)
            return (void *)(p + i);
    }
    return (void *)0;
}

#endif /* GEMINI_CF_COMPAT_MEMCHR_SHIM_H */
