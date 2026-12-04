#include "hb_ext_lifecycle.h"
#include <assert.h>
#include <stddef.h>

struct counter {
    hb_ext_slot_t *slot;
    unsigned launches, returns, refreshes;
    uint32_t last_id, last_kind;
};

static void observe(void *ctx, const hb_ext_event_t *event)
{
    struct counter *c = ctx;
    assert(!hb_ext_detach(c->slot));
    assert(!hb_ext_send(c->slot, event));
    switch (event->kind) {
    case HB_EXT_BEFORE_APP_LAUNCH:
        ++c->launches;
        c->last_id = event->app_id;
        c->last_kind = event->app_kind;
        break;
    case HB_EXT_HOME_RETURN:
        ++c->returns;
        break;
    case HB_EXT_CATALOG_REFRESHED:
        ++c->refreshes;
        break;
    }
}

int main(void)
{
    hb_ext_slot_t slot = {0};
    struct counter c = {.slot = &slot};
    hb_ext_observer_t observer = {
        .version = HB_EXT_LIFECYCLE_VERSION, .size = sizeof(observer),
        .notify = observe, .context = &c
    };
    const hb_ext_event_t launch = {HB_EXT_BEFORE_APP_LAUNCH, 17, 3};
    const hb_ext_event_t home = {.kind = HB_EXT_HOME_RETURN};
    const hb_ext_event_t refresh = {.kind = HB_EXT_CATALOG_REFRESHED};

    assert(hb_ext_send(&slot, &home));
    assert(!hb_ext_attach(&slot, NULL));
    hb_ext_observer_t bad = observer;
    bad.version++;
    assert(!hb_ext_attach(&slot, &bad));
    bad = observer;
    bad.size--;
    assert(!hb_ext_attach(&slot, &bad));
    bad = observer;
    bad.notify = NULL;
    assert(!hb_ext_attach(&slot, &bad));

    assert(hb_ext_attach(&slot, &observer));
    assert(!hb_ext_attach(&slot, &observer));
    observer.context = NULL; /* The slot owns its copy of the descriptor. */
    assert(hb_ext_send(&slot, &launch));
    assert(hb_ext_send(&slot, &home));
    assert(hb_ext_send(&slot, &refresh));
    assert(c.launches == 1 && c.last_id == 17 && c.last_kind == 3);
    assert(c.returns == 1 && c.refreshes == 1);
    assert(hb_ext_detach(&slot));
    assert(slot.observer.notify == NULL && slot.observer.context == NULL);
    assert(hb_ext_send(&slot, &home));
    assert(c.returns == 1);
    assert(hb_ext_detach(&slot));
    observer.context = &c;
    assert(hb_ext_attach(&slot, &observer));
    assert(hb_ext_send(&slot, &refresh));
    assert(c.refreshes == 2);
    assert(hb_ext_detach(&slot));
}
