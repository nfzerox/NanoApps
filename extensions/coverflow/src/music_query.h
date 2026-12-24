#ifndef CF_MUSIC_QUERY_H
#define CF_MUSIC_QUERY_H
#include <stddef.h>
#include "cf_native_api.h"

/* A new model can still share the native Songs controller's album filter.
 * Request a model with its own query state. Never retry in a shared mode.
 * Release the owned model during this UI turn, including on early returns. */
typedef void *(*cf_lib_create_t)(uint32_t mode);

static inline void *cf_music_query_begin(int ready, cf_lib_create_t create)
{
    if (!ready) return NULL;
    enum { PRIVATE_MODE = 3, SONGS = 1 };
    void *lib = create(PRIVATE_MODE);
    if (!lib) return NULL;
    const uintptr_t *vt = *(const uintptr_t *const *)lib;
    typedef void (*clear_fn)(void *);
    typedef void (*media_mask_fn)(void *, uint32_t, uint32_t);
    ((clear_fn)vt[CF_LIB_VT_CLEAR_PRIVATE / 4u])(lib);
    ((media_mask_fn)vt[CF_LIB_VT_MEDIA_MASK / 4u])(lib, SONGS, 0);
    return lib;
}
#endif
