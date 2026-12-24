#include "music_query.h"
#include <assert.h>
#include <stdio.h>

typedef struct { const uintptr_t *vt; unsigned album, phase; } Model;
static Model native, local;
static unsigned calls, fail;
static void clear(void *p)
{
    Model *m = p;
    assert(m == &local && m->phase == 0);
    m->album = 0;
    m->phase = 1;
}
static void mask(void *p, uint32_t allowed, uint32_t excluded)
{
    Model *m = p;
    assert(m == &local && m->phase == 1 && allowed == 1 && !excluded);
    m->phase = 2;
}
static void *create(uint32_t mode)
{
    ++calls;
    if (fail) return NULL;
    return mode == 3 ? &local : &native;
}
int main(void)
{
    static const uintptr_t table[] = {
        [0x4c / 4] = (uintptr_t)clear, [0x74 / 4] = (uintptr_t)mask
    };
    native = (Model){table, 17, 0};
    local = (Model){table, 7, 0};
    assert(!cf_music_query_begin(0, create) && !calls);
    fail = 1;
    assert(!cf_music_query_begin(1, create) && calls == 1);
    fail = 0;
    Model *query = cf_music_query_begin(1, create);
    assert(query == &local && query->phase == 2 && query->album == 0 && calls == 2);
    query->album = 5;
    assert(native.album == 17 && native.phase == 0);
    puts("PASS: private audio query, unchanged native selection, unavailable provider and no fallback");
}
