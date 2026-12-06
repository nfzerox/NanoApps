/*
 * hb_statusicon.c — find the status-bar icon API through the resident (see hb_statusicon.h).
 */
#include "hb_shared.h"
#include "hb_statusicon.h"

const hb_statusicon_api_t *hb_statusicon(void)
{
    if (!hb_shared || hb_shared->magic != HB_SHARED_MAGIC)
        return 0;
    if (hb_shared->statusicon.magic != HB_STATUSICON_SLOT_MAGIC || !hb_shared->statusicon.get)
        return 0;
    {
        const hb_statusicon_api_t *api = hb_shared->statusicon.get();
        if (!api || api->magic != HB_STATUSICON_API_MAGIC ||
            api->version < HB_STATUSICON_API_VERSION || api->size < sizeof(hb_statusicon_api_t))
            return 0;
        return api;
    }
}
