/* Optional host-owned lifecycle observer. All operations run on the same
 * serialized UI context. The host alone owns and accesses the slot. */
#ifndef HB_EXT_LIFECYCLE_H
#define HB_EXT_LIFECYCLE_H

#include <stdint.h>

#define HB_EXT_LIFECYCLE_VERSION 1u

enum hb_ext_event_kind {
    HB_EXT_BEFORE_APP_LAUNCH = 1,
    HB_EXT_HOME_RETURN,
    HB_EXT_CATALOG_REFRESHED
};

typedef struct {
    uint32_t kind;
    /* Valid for BEFORE_APP_LAUNCH. Zero for the other v1 events. */
    uint32_t app_id;
    uint32_t app_kind;
} hb_ext_event_t;

typedef struct {
    uint32_t version;
    uint32_t size;
    /* event is borrowed for this call only. */
    void (*notify)(void *context, const hb_ext_event_t *event);
    void *context;
} hb_ext_observer_t;

typedef struct {
    /* Zero-initialize once. The observer descriptor is copied on attach. */
    hb_ext_observer_t observer;
    int dispatching;
} hb_ext_slot_t;

/* Attach after successful extension initialization. The owner keeps the
 * callback and context alive until detach succeeds. */
static inline int hb_ext_attach(hb_ext_slot_t *slot, const hb_ext_observer_t *observer)
{
    if (slot->observer.notify || !observer ||
        observer->version != HB_EXT_LIFECYCLE_VERSION ||
        observer->size < sizeof(*observer) || !observer->notify)
        return 0;
    slot->observer = *observer;
    return 1;
}

/* Completing detach releases all references held by this slot. During a
 * notification it returns 0: defer cleanup until the outer send returns. */
static inline int hb_ext_detach(hb_ext_slot_t *slot)
{
    if (slot->dispatching)
        return 0;
    const hb_ext_observer_t empty = {0, 0, 0, 0};
    slot->observer = empty;
    return 1;
}

/* An empty slot is a successful no-op. A nested send returns 0 so the
 * host can defer it until the current notification finishes. */
static inline int hb_ext_send(hb_ext_slot_t *slot, const hb_ext_event_t *event)
{
    if (slot->dispatching || !event)
        return 0;
    if (slot->observer.notify) {
        slot->dispatching = 1;
        slot->observer.notify(slot->observer.context, event);
        slot->dispatching = 0;
    }
    return 1;
}
#endif
