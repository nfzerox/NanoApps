/*
 * hb_bt.c — find the Bluetooth serial API through the resident (see hb_bt.h).
 * SPDX-License-Identifier: MIT
 */
#include "hb_shared.h"
#include "hb_bt.h"

const hb_bt_api_t *hb_bt(void)
{
    if (!hb_shared || hb_shared->magic != HB_SHARED_MAGIC)
        return 0;
    if (hb_shared->bt.magic != HB_BT_SLOT_MAGIC || !hb_shared->bt.get)
        return 0;
    {
        const hb_bt_api_t *api = hb_shared->bt.get();
        if (!api || api->magic != HB_BT_API_MAGIC ||
            api->version < HB_BT_API_VERSION || api->size < sizeof(hb_bt_api_t))
            return 0;
        return api;
    }
}

void hb_bt_uuid16(hb_bt_service_t *s, uint16_t uuid16)
{
    static const uint8_t base[16] = {
        0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x10, 0x00, 0x80, 0x00, 0x00, 0x80, 0x5f, 0x9b, 0x34, 0xfb
    };
    for (int i = 0; i < 16; i++) { s->uuid[i] = base[i]; s->mask[i] = 0xff; }
    s->uuid[2] = (uint8_t)(uuid16 >> 8);
    s->uuid[3] = (uint8_t)uuid16;
}
