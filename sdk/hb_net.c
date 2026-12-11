/*
 * hb_net.c — find the netd API through the resident (see hb_net.h).
 */
#include "hb_shared.h"
#include "hb_net.h"

const hb_net_api_t *hb_net(void)
{
    if (!hb_shared || hb_shared->magic != HB_SHARED_MAGIC)
        return 0;
    if (hb_shared->net.magic != HB_NET_SLOT_MAGIC || !hb_shared->net.get)
        return 0;
    const hb_net_api_t *api = hb_shared->net.get();
    if (!api || api->magic != HB_NET_API_MAGIC || api->version < HB_NET_API_VERSION ||
        api->size < HB_NET_API_V1_SIZE)
        return 0;
    return api;
}
