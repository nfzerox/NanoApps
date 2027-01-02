/*
 * sys_arch.c — lwIP OS layer on the firmware's recursive pthread mutexes,
 * condition variables and threads (see ../fw.h).
 */
#include "lwip/opt.h"
#include "lwip/sys.h"
#include "lwip/err.h"
#include "../fw.h"
#include "../netd_log.h"

int netd_errno;

static fw_mutex_t s_protect;

/* ---- Init, time, protection ---------------------------------------------- */

void sys_init(void)
{
    fw_mutex_init(&s_protect);
}

u32_t sys_now(void)
{
    return fw_now_ms();
}

sys_prot_t sys_arch_protect(void)
{
    fw_mutex_lock(&s_protect);    /* recursive mutex: nesting is safe */
    return 0;
}

void sys_arch_unprotect(sys_prot_t pval)
{
    (void)pval;
    fw_mutex_unlock(&s_protect);
}

/* ---- Random numbers -------------------------------------------------------- */

static u32_t s_rand_state;

void netd_rand_seed(u32_t seed)
{
    s_rand_state ^= seed ? seed : 0x9e3779b9u;
}

unsigned int netd_rand(void)
{
    sys_prot_t p = sys_arch_protect();
    u32_t x = s_rand_state;
    if (x == 0)
        x = 0x6d2b79f5u ^ (*(volatile u32_t *)0x3c700084u);
    x ^= x << 13;
    x ^= x >> 17;
    x ^= x << 5;
    s_rand_state = x;
    sys_arch_unprotect(p);
    return x;
}

/* ---- Wait helper ------------------------------------------------------------ */

/* Remaining milliseconds of a `timeout` (0 = forever) started at `start`, or
 * 0 when it has expired. Forever waits poll every 10 s, which costs nothing. */
static u32_t remaining_ms(u32_t start, u32_t timeout)
{
    if (timeout == 0)
        return 10000;
    u32_t elapsed = sys_now() - start;
    return elapsed >= timeout ? 0 : timeout - elapsed;
}

/* ---- Registry of OS objects --------------------------------------------------
 * lwIP never tears its semaphores, mutexes and mailboxes down: it frees the memory
 * around them and later creates new ones in the same place. Each one owns OS handles,
 * so every object is remembered here. Creating one over a slot we already know
 * destroys the old one first, and unloading destroys whatever is left. */

enum { REG_SEM = 1, REG_MUTEX = 2, REG_MBOX = 3 };
#define NETD_REG_MAX 192u

static struct { void *p; uint8_t kind; } s_reg[NETD_REG_MAX];
static unsigned s_reg_n;
static int      s_reg_full;

static void reg_destroy(void *p, uint8_t kind)
{
    switch (kind) {
    case REG_SEM:
        fw_cond_destroy(&((sys_sem_t *)p)->cond);
        fw_mutex_destroy(&((sys_sem_t *)p)->lock);
        break;
    case REG_MUTEX:
        fw_mutex_destroy(&((sys_mutex_t *)p)->lock);
        break;
    case REG_MBOX:
        fw_cond_destroy(&((sys_mbox_t *)p)->not_empty);
        fw_cond_destroy(&((sys_mbox_t *)p)->not_full);
        fw_mutex_destroy(&((sys_mbox_t *)p)->lock);
        break;
    }
}

/* Call before the object is (re)initialised. */
static void reg_add(void *p, uint8_t kind)
{
    sys_prot_t pr = sys_arch_protect();
    for (unsigned i = 0; i < s_reg_n; i++) {
        if (s_reg[i].p == p) {
            reg_destroy(p, s_reg[i].kind);
            s_reg[i].kind = kind;
            sys_arch_unprotect(pr);
            return;
        }
    }
    if (s_reg_n < NETD_REG_MAX) {
        s_reg[s_reg_n].p = p;
        s_reg[s_reg_n].kind = kind;
        s_reg_n++;
    } else {
        s_reg_full = 1;
    }
    sys_arch_unprotect(pr);
}

/* Destroy everything that is left, then the protection mutex itself. Only once every
 * netd thread has stopped. Returns 0 when something could not be accounted for. */
int netd_sys_shutdown(void)
{
    int ok = !s_reg_full;
    for (unsigned i = 0; i < s_reg_n; i++)
        reg_destroy(s_reg[i].p, s_reg[i].kind);
    s_reg_n = 0;
    fw_mutex_destroy(&s_protect);
    return ok;
}

/* ---- Semaphores ------------------------------------------------------------- */

err_t sys_sem_new(sys_sem_t *sem, u8_t count)
{
    reg_add(sem, REG_SEM);
    if (!fw_mutex_init(&sem->lock) || !fw_cond_init(&sem->cond))
        return ERR_MEM;
    sem->count = count;
    sem->valid = NETD_SYS_VALID;
    return ERR_OK;
}

void sys_sem_free(sys_sem_t *sem)
{
    /* The firmware objects need no teardown beyond invalidation here; their
     * storage belongs to the owning lwIP structure. */
    sem->valid = 0;
}

void sys_sem_signal(sys_sem_t *sem)
{
    fw_mutex_lock(&sem->lock);
    sem->count++;
    fw_cond_signal(&sem->cond);
    fw_mutex_unlock(&sem->lock);
}

u32_t sys_arch_sem_wait(sys_sem_t *sem, u32_t timeout)
{
    u32_t start = sys_now();
    fw_mutex_lock(&sem->lock);
    while (sem->count == 0) {
        u32_t left = remaining_ms(start, timeout);
        if (left == 0) {
            fw_mutex_unlock(&sem->lock);
            return SYS_ARCH_TIMEOUT;
        }
        fw_cond_wait_ms(&sem->cond, &sem->lock, left);
    }
    sem->count--;
    fw_mutex_unlock(&sem->lock);
    u32_t waited = sys_now() - start;
    return waited == SYS_ARCH_TIMEOUT ? waited - 1 : waited;
}

/* ---- Mutexes ---------------------------------------------------------------- */

err_t sys_mutex_new(sys_mutex_t *mutex)
{
    reg_add(mutex, REG_MUTEX);
    if (!fw_mutex_init(&mutex->lock))
        return ERR_MEM;
    mutex->valid = NETD_SYS_VALID;
    return ERR_OK;
}

void sys_mutex_free(sys_mutex_t *mutex)
{
    mutex->valid = 0;
}

void sys_mutex_lock(sys_mutex_t *mutex)
{
    fw_mutex_lock(&mutex->lock);
}

void sys_mutex_unlock(sys_mutex_t *mutex)
{
    fw_mutex_unlock(&mutex->lock);
}

/* ---- Mailboxes -------------------------------------------------------------- */

err_t sys_mbox_new(sys_mbox_t *mbox, int size)
{
    if (size <= 0 || size > NETD_MBOX_MAX)
        size = NETD_MBOX_MAX;
    reg_add(mbox, REG_MBOX);
    if (!fw_mutex_init(&mbox->lock) || !fw_cond_init(&mbox->not_empty) ||
        !fw_cond_init(&mbox->not_full))
        return ERR_MEM;
    mbox->size = (uint32_t)size;
    mbox->head = 0;
    mbox->count = 0;
    mbox->valid = NETD_SYS_VALID;
    return ERR_OK;
}

void sys_mbox_free(sys_mbox_t *mbox)
{
    if (mbox->count != 0)
        NETD_LOG("MBOXLEAK", mbox->count, 0);
    mbox->valid = 0;
}

static void mbox_put_locked(sys_mbox_t *mbox, void *msg)
{
    mbox->slots[(mbox->head + mbox->count) % mbox->size] = msg;
    mbox->count++;
    fw_cond_signal(&mbox->not_empty);
}

static void *mbox_get_locked(sys_mbox_t *mbox)
{
    void *msg = mbox->slots[mbox->head];
    mbox->head = (mbox->head + 1) % mbox->size;
    mbox->count--;
    fw_cond_signal(&mbox->not_full);
    return msg;
}

void sys_mbox_post(sys_mbox_t *mbox, void *msg)
{
    fw_mutex_lock(&mbox->lock);
    while (mbox->count == mbox->size)
        fw_cond_wait_ms(&mbox->not_full, &mbox->lock, 10000);
    mbox_put_locked(mbox, msg);
    fw_mutex_unlock(&mbox->lock);
}

err_t sys_mbox_trypost(sys_mbox_t *mbox, void *msg)
{
    err_t r = ERR_MEM;
    fw_mutex_lock(&mbox->lock);
    if (mbox->count < mbox->size) {
        mbox_put_locked(mbox, msg);
        r = ERR_OK;
    }
    fw_mutex_unlock(&mbox->lock);
    return r;
}

err_t sys_mbox_trypost_fromisr(sys_mbox_t *mbox, void *msg)
{
    return sys_mbox_trypost(mbox, msg);
}

u32_t sys_arch_mbox_fetch(sys_mbox_t *mbox, void **msg, u32_t timeout)
{
    u32_t start = sys_now();
    fw_mutex_lock(&mbox->lock);
    while (mbox->count == 0) {
        u32_t left = remaining_ms(start, timeout);
        if (left == 0) {
            fw_mutex_unlock(&mbox->lock);
            if (msg)
                *msg = NULL;
            return SYS_ARCH_TIMEOUT;
        }
        fw_cond_wait_ms(&mbox->not_empty, &mbox->lock, left);
    }
    void *m = mbox_get_locked(mbox);
    fw_mutex_unlock(&mbox->lock);
    if (msg)
        *msg = m;
    u32_t waited = sys_now() - start;
    return waited == SYS_ARCH_TIMEOUT ? waited - 1 : waited;
}

u32_t sys_arch_mbox_tryfetch(sys_mbox_t *mbox, void **msg)
{
    u32_t r = SYS_MBOX_EMPTY;
    fw_mutex_lock(&mbox->lock);
    if (mbox->count != 0) {
        void *m = mbox_get_locked(mbox);
        if (msg)
            *msg = m;
        r = 0;
    }
    fw_mutex_unlock(&mbox->lock);
    return r;
}

/* ---- Threads ---------------------------------------------------------------- */

#define NETD_MAX_THREADS 4

typedef struct {
    fw_thread_t     handle;
    lwip_thread_fn  fn;
    void           *arg;
    const char     *name;
    volatile int    done;
} netd_thread_rec_t;

static netd_thread_rec_t s_threads[NETD_MAX_THREADS];
static unsigned          s_thread_count;
static netd_thread_rec_t *s_tcpip_rec;   /* the first (only) lwIP thread */

/* The lwIP thread never returns on its own. Unloading posts a callback to it that
 * calls this, which detaches the thread (so the OS reaps it) and ends it. The thread
 * leaves our code at the final call, so the image can be freed afterwards. */
void netd_sys_tcpip_exit(void)
{
    netd_thread_rec_t *rec = s_tcpip_rec;
    NETD_LOG("TCPEXIT", 0, 0);
    fw_thread_detach(&rec->handle);
    rec->done = 1;
    fw_thread_exit();
}

int netd_sys_tcpip_done(void)
{
    return s_tcpip_rec == NULL || s_tcpip_rec->done;
}

static void *thread_trampoline(void *p)
{
    netd_thread_rec_t *rec = (netd_thread_rec_t *)p;
    rec->fn(rec->arg);
    NETD_LOG("THREXIT", (uint32_t)(uintptr_t)rec->fn, 0);
    fw_thread_exit();
    return NULL;
}

sys_thread_t sys_thread_new(const char *name, lwip_thread_fn thread, void *arg,
                            int stacksize, int prio)
{
    (void)stacksize;
    sys_prot_t p = sys_arch_protect();
    if (s_thread_count >= NETD_MAX_THREADS) {
        sys_arch_unprotect(p);
        LWIP_ASSERT("netd: too many threads", 0);
        return NULL;
    }
    netd_thread_rec_t *rec = &s_threads[s_thread_count++];
    if (!s_tcpip_rec)
        s_tcpip_rec = rec;
    sys_arch_unprotect(p);
    rec->fn = thread;
    rec->arg = arg;
    rec->name = name;
    if (!fw_thread_create(&rec->handle, prio, thread_trampoline, rec)) {
        NETD_LOG("THRFAIL", 0, 0);
        LWIP_ASSERT("netd: thread create failed", 0);
        return NULL;
    }
    if (name)
        fw_thread_set_name(&rec->handle, name);
    return &rec->handle;
}
