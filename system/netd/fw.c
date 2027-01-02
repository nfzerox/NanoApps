/*
 * fw.c — checked bindings to firmware 1.1.2 Bluetooth and threading services.
 */
#include "fw.h"
#include "fw_table.h"

#define THUMB(a) ((uintptr_t)(a) | 1u)

enum {
#define X(name, addr, ...) FW_IDX_##name,
    NETD_FW_BINDINGS(X)
#undef X
    FW_IDX_COUNT
};

typedef struct {
    uint32_t addr;
    uint8_t  bytes[8];
} fw_binding_t;

static const fw_binding_t s_bindings[FW_IDX_COUNT] = {
#define X(name, addr, b0, b1, b2, b3, b4, b5, b6, b7) \
    { addr, { b0, b1, b2, b3, b4, b5, b6, b7 } },
    NETD_FW_BINDINGS(X)
#undef X
};

static const uint8_t s_avdtp_policy[24] = NETD_FW_AVDTP_POLICY_BYTES;

static uint32_t s_failures = 0xffffffffu;   /* not yet verified */
static uint32_t s_policy[6];                /* our copy, 4-byte aligned */

#define FN(idx) ((uintptr_t)THUMB(s_bindings[FW_IDX_##idx].addr))

int fw_verify(void)
{
    uint32_t failures = 0;
    for (unsigned i = 0; i < FW_IDX_COUNT; i++) {
        const volatile uint8_t *p = (const volatile uint8_t *)(uintptr_t)s_bindings[i].addr;
        for (unsigned j = 0; j < 8; j++) {
            if (p[j] != s_bindings[i].bytes[j]) {
                failures |= 1u << i;
                break;
            }
        }
    }
    const volatile uint8_t *pol = (const volatile uint8_t *)(uintptr_t)NETD_FW_AVDTP_POLICY_ADDR;
    for (unsigned j = 0; j < sizeof s_avdtp_policy; j++) {
        if (pol[j] != s_avdtp_policy[j]) {
            failures |= 1u << 31;
            break;
        }
    }
#define X(addr, value) \
    if (*(const volatile uint32_t *)(uintptr_t)(addr) != (value)) failures |= 1u << 30;
    NETD_FW_DATA_CHECKS(X)
#undef X
    s_failures = failures;
    return failures == 0;
}

int fw_stack_running(void)
{
    return *(const volatile uint32_t *)(uintptr_t)NETD_FW_STACK_RUNNING_ADDR != 0;
}

int fw_stack_enter(void)
{
    /* STACK_TERMINATE clears the flag long before it destroys the mutex (it
     * first waits for the stack loop to exit), so checking before and after
     * taking the lock never touches a destroyed mutex in practice. */
    if (!fw_stack_running())
        return 0;
    fw_stack_lock();
    if (!fw_stack_running()) {
        fw_stack_unlock();
        return 0;
    }
    return 1;
}

uint32_t fw_verify_failures(void)
{
    return s_failures;
}

/* ---- Bluetooth stack ------------------------------------------------------ */

void fw_stack_lock(void)   { ((void (*)(void))FN(STACK_LOCK))(); }
void fw_stack_unlock(void) { ((void (*)(void))FN(STACK_UNLOCK))(); }

uint32_t fw_l2cap_register(uint16_t psm, fw_connect_ind_t cb)
{
    if (!fw_stack_enter())
        return FW_ERR_STACK_DOWN;
    uint32_t r = ((uint32_t (*)(uint32_t, fw_connect_ind_t))FN(L2CAP_REGISTER))(psm, cb);
    fw_stack_unlock();
    return r;
}

uint32_t fw_l2cap_deregister(uint16_t psm)
{
    if (!fw_stack_enter())
        return FW_ERR_STACK_DOWN;
    uint32_t r = ((uint32_t (*)(uint32_t))FN(L2CAP_DEREGISTER))(psm);
    fw_stack_unlock();
    return r;
}

typedef uint32_t (*l2cap_connect_fn)(fw_connect_cfm_t, fw_disconnect_ind_t, fw_recv_ind_t,
                                     uint32_t, const uint8_t *, const fw_l2cap_params_t *,
                                     uint16_t *, const void *);

uint32_t fw_l2cap_connect(fw_connect_cfm_t cfm, fw_disconnect_ind_t disc, fw_recv_ind_t recv,
                          uint16_t psm, const uint8_t bdaddr[6],
                          const fw_l2cap_params_t *params, uint16_t *out_cid,
                          const void *policy)
{
    if (!fw_stack_enter())
        return FW_ERR_STACK_DOWN;
    uint32_t r = ((l2cap_connect_fn)FN(L2CAP_CONNECT))(cfm, disc, recv, psm, bdaddr,
                                                        params, out_cid, policy);
    fw_stack_unlock();
    return r;
}

typedef uint32_t (*l2cap_write_fn)(fw_write_cfm_t, uint32_t, const void *,
                                   const uint8_t *, uint32_t);

uint32_t fw_l2cap_write(fw_write_cfm_t cfm, uint16_t cid, const uint8_t *buf, uint16_t len)
{
    if (!fw_stack_enter())
        return FW_ERR_STACK_DOWN;
    uint32_t r = ((l2cap_write_fn)FN(L2CAP_WRITE))(cfm, cid, NULL, buf, len);
    fw_stack_unlock();
    return r;
}

uint32_t fw_l2cap_disconnect(uint16_t cid)
{
    if (!fw_stack_enter())
        return FW_ERR_STACK_DOWN;
    uint32_t r = ((uint32_t (*)(uint32_t))FN(L2CAP_DISCONNECT))(cid);
    fw_stack_unlock();
    return r;
}

int fw_local_bdaddr(uint8_t out[6])
{
    uint8_t tmp[8];
    if (!fw_stack_enter())
        return -1;
    int r = (int)((uint32_t (*)(uint8_t *))FN(GET_LOCAL_BDADDR))(tmp);
    fw_stack_unlock();
    for (unsigned i = 0; i < 6; i++)
        out[i] = tmp[i];
    return r;
}

const void *fw_policy_for(uint32_t service_uuid)
{
    const uint8_t *src = s_avdtp_policy;
    uint8_t *dst = (uint8_t *)s_policy;
    for (unsigned i = 0; i < sizeof s_policy; i++)
        dst[i] = src[i];
    s_policy[1] = service_uuid;
    return s_policy;
}

/* ---- Threads and synchronisation ----------------------------------------- */

int fw_thread_create(fw_thread_t *t, int prio, void *(*entry)(void *), void *arg)
{
    typedef int (*fn_t)(fw_thread_t *, int, void *(*)(void *), void *);
    return ((fn_t)FN(THREAD_CREATE))(t, prio, entry, arg);
}

void fw_thread_set_name(fw_thread_t *t, const char *name)
{
    /* The wrapper takes the thread handle value, as the L2CAP TX loop does. */
    ((int (*)(uint32_t, const char *))FN(THREAD_SET_NAME))(t->w[0], name);
}

void fw_thread_exit(void)
{
    ((void (*)(void))FN(THREAD_EXIT))();
}

uint32_t fw_thread_self(void)
{
    return ((uint32_t (*)(void))FN(THREAD_SELF))();
}

void fw_thread_detach(fw_thread_t *t)
{
    ((int (*)(fw_thread_t *))FN(THREAD_DETACH))(t);
}

int fw_mutex_destroy(fw_mutex_t *m)
{
    return ((int (*)(fw_mutex_t *))FN(MUTEX_DESTROY))(m);
}

int fw_cond_destroy(fw_cond_t *c)
{
    return ((int (*)(fw_cond_t *))FN(COND_DESTROY))(c);
}

int fw_mutex_init(fw_mutex_t *m)
{
    for (unsigned i = 0; i < sizeof m->w / sizeof m->w[0]; i++)
        m->w[i] = 0;
    return ((int (*)(fw_mutex_t *))FN(MUTEX_INIT))(m);
}

void fw_mutex_lock(fw_mutex_t *m)   { ((int (*)(fw_mutex_t *))FN(MUTEX_LOCK))(m); }
void fw_mutex_unlock(fw_mutex_t *m) { ((int (*)(fw_mutex_t *))FN(MUTEX_UNLOCK))(m); }

int fw_cond_init(fw_cond_t *c)
{
    for (unsigned i = 0; i < sizeof c->w / sizeof c->w[0]; i++)
        c->w[i] = 0;
    /* Returns a 64-bit pair; the low word is the success flag. */
    return (int)(uint32_t)((uint64_t (*)(fw_cond_t *))FN(COND_INIT))(c);
}

void fw_cond_signal(fw_cond_t *c)
{
    ((int (*)(fw_cond_t *))FN(COND_SIGNAL))(c);
}

int fw_cond_wait_ms(fw_cond_t *c, fw_mutex_t *m, uint32_t ms)
{
    typedef uint32_t (*fn_t)(fw_cond_t *, fw_mutex_t *, uint32_t, uint32_t);
    uint32_t r = ((fn_t)FN(COND_TIMEDWAIT))(c, m, ms, 0);
    return r == FW_COND_TIMEOUT ? FW_COND_TIMEOUT : 0;
}

void fw_sleep_ms(uint32_t ms)
{
    ((void (*)(uint32_t))FN(USLEEP))(ms * 1000u);
}

/* ---- Clock ---------------------------------------------------------------- */

#define HWTIMER_CNTL (*(volatile uint32_t *)0x3c700084u)

static fw_mutex_t s_clock_lock;
static int        s_clock_ready;
static uint32_t   s_clock_last_us;
static uint32_t   s_clock_rem_us;
static uint32_t   s_clock_ms;

void fw_clock_shutdown(void)
{
    if (s_clock_ready) {
        fw_mutex_destroy(&s_clock_lock);
        s_clock_ready = 0;
    }
}

uint32_t fw_now_ms(void)
{
    if (!s_clock_ready) {
        /* First call happens on the loading (UI) thread before any netd thread
         * exists, so this one-time initialisation is not racy. */
        fw_mutex_init(&s_clock_lock);
        s_clock_last_us = HWTIMER_CNTL;
        s_clock_ready = 1;
    }
    fw_mutex_lock(&s_clock_lock);
    uint32_t now = HWTIMER_CNTL;
    uint32_t total = s_clock_rem_us + (now - s_clock_last_us);
    s_clock_last_us = now;
    uint32_t add = total / 1000u;
    s_clock_rem_us = total - add * 1000u;
    s_clock_ms += add;
    uint32_t r = s_clock_ms;
    fw_mutex_unlock(&s_clock_lock);
    return r;
}
