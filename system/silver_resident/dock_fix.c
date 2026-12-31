/* 1.1.2 A1717 dock fix, adapted from Raphmatt/nano7-a1717-dock (MIT).
 * See LICENSE.compat. All hook code/state belongs to the resident's heap.
 * The stock ID writer is only 30 bytes plus two literals. Reproduce its
 * checked behavior below instead of relocating its PC-relative instructions.
 * An absolute entry jump works even when the resident is >16 MB away. */
#include "hb_sdk.h"
#include "hb_silver_uitask.h"
#include "compat_fixes.h"

#define ID_WRITER    0x084df4c4u
#define ID_RECORD    0x08ae77a0u
#define ID_NOTIFY    0x08427a61u
#define ID_NOTIFY_OBJ 0x089187d4u
#define MEMCPY      0x0842d6e0u /* ARM entry */
#define UI_POST     0x0802fbd9u
#define UI_POST_OBJ 0x0842a995u
#define PORT_STATE      0x08918558u
#define ACC_FLAGS       0x08a944ccu /* +0xb1: accessory accepted */
#define POWER           0x080d0409u
#define SLEEP           0x0842b1ddu
#define AUDIO_PLAYER    0x0841bfb5u /* void *audio_player(void) */
#define AUDIO_SET_ROUTE 0x0824dd13u /* audio_player_set_route(player, route, 0): 0 HP, 1 MikeyBus */
#define ACC_PROD_CMP    0x08025392u /* earpods.c changes "cmp r0,#2" -> "cmp r0,#0xe1" */

typedef uint32_t (*fn0)(void);
typedef uint32_t (*fn1)(uint32_t);
typedef uint32_t (*fn2)(uint32_t, uint32_t);
typedef uint32_t (*fn5)(uint32_t, uint32_t, uint32_t, uint32_t, uint32_t);
typedef void *(*copy_fn)(void *, const void *, uint32_t);

/* Full function and literal pool, read back through C6/98 on stock 39A10023. */
static const uint8_t original[] = {
    0x10,0xb5,0x41,0x78,0x02,0x29,0x09,0xd1,
    0x81,0x1c,0x05,0x48,0x1a,0x22,0x4e,0xf7,
    0x06,0xe9,0xbd,0xe8,0x10,0x40,0x03,0x48,
    0x48,0xf7,0xc0,0xba,0x10,0xbd,0x00,0x00,
    0xa0,0x77,0xae,0x08,0xd4,0x87,0x91,0x08
};
static uint8_t installed;
static volatile uint8_t dock_seen;
static volatile uint8_t dock_powered;

static void dock_set_route(uint32_t route)
{
    void *player = ((void *(*)(void))AUDIO_PLAYER)();
    if (player)
        ((void (*)(void *, uint32_t, uint32_t))AUDIO_SET_ROUTE)(player, route, 0u);
}

void hb_dock_on_detach(void)
{
    if (!dock_powered) return;
    dock_powered = 0;
    dock_seen = 0;
    dock_set_route(0u);
    if (*(const volatile uint8_t *)PORT_STATE >= 4u)
        ((fn2)POWER)(4u, 0u);
}

void hb_dock_ui_poll(void)
{
    if (!dock_powered) return;
    uint8_t acc_ok = *(const volatile uint8_t *)(ACC_FLAGS + 0xb1u);
    uint8_t state  = *(const volatile uint8_t *)PORT_STATE;
    if (acc_ok == 0u || state == 0u)
        hb_dock_on_detach();
}

static void dock_power_on(void)
{
    uint8_t seen_active = 0;
    for (unsigned i = 0; i < 40; i++) {
        if (!dock_seen) return;
        uint8_t state = *(volatile uint8_t *)PORT_STATE;
        if (state == 3) {
            dock_set_route(1u);
            if (*(const volatile uint8_t *)PORT_STATE == 3u)
                ((fn2)POWER)(4, 1);
            dock_powered = 1;
            return;
        }
        if (state >= 4 || (seen_active && state == 0)) return;
        if (state > 0) seen_active = 1;
        ((fn2)SLEEP)(25, 0);
    }
    /* No power call after timeout or detach. Stock detach turns power off. */
}

static uint32_t dock_id_writer(uint32_t address)
{
    volatile uint8_t *p = (volatile uint8_t *)address;
    if (p[1] != 2) return address; /* stock path does not consume this packet */
    int apple = p[15] == 0x05 && p[16] == 0xac && p[18] == 0;
    int earpods_unlocked = (*(const volatile uint8_t *)ACC_PROD_CMP == 0xe1u);
    dock_seen = apple && p[19] == 5;
    /* Stock accepts product 1 or 2 identically; when earpods.c repurposes the
     * second check (cmp r0,#2 -> #0xe1), map both A1717 (5) and product 2 to 1. */
    if (dock_seen) p[19] = earpods_unlocked ? 1u : 2u;
    else if (apple && p[19] == 2 && earpods_unlocked) p[19] = 1u;
    /* Apple's Lightning to 3.5 mm adapter (0x00CC): handle it like the Lightning EarPods (0x00E1). */
    else if (apple && p[19] == 0xccu && earpods_unlocked) p[19] = 0xe1u;
    ((copy_fn)MEMCPY)((void *)ID_RECORD, (const void *)(address + 2), 26);
    uint32_t result = ((fn1)ID_NOTIFY)(ID_NOTIFY_OBJ);
    if (dock_seen)
        ((fn5)UI_POST)(((fn0)UI_POST_OBJ)(),
                      (uint32_t)(uintptr_t)dock_power_on | 1u, 0, 0, 0);
    return result;
}

int hb_dock_fix(void)
{
    if (installed) return 2;
    const volatile uint8_t *p = (const volatile uint8_t *)ID_WRITER;
    for (unsigned i = 0; i < sizeof original; i++)
        if (p[i] != original[i]) return 0;
    hb_silver_repoint_function(ID_WRITER, (void *)dock_id_writer);
    installed = 1;
    return 1;
}
