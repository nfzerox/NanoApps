#include "hb_silver_timer.h"
#include "hb_silver_timer_addrs.h"

/* Same event server and call signatures as the resident surface timer. */
void hb_silver_timer_open(hb_silver_timer_t *timer, void *receiver)
{
    for (unsigned i = 0; i < sizeof(timer->storage); i++) timer->storage[i] = 0;
    ((void (*)(void *, void *, void *, void *))(A_TIMER_CTOR | 1u))(timer, receiver, 0, 0);
}
void hb_silver_timer_arm(hb_silver_timer_t *timer, unsigned milliseconds)
{
    ((void (*)(void *, long long))(A_TIMER_SET | 1u))(timer, (long long)milliseconds);
    ((void (*)(void *))(A_TIMER_START | 1u))(timer);
}
void hb_silver_timer_stop(hb_silver_timer_t *timer)
{
    ((void (*)(void *))(A_TIMER_STOP | 1u))(timer);
}
void hb_silver_timer_close(hb_silver_timer_t *timer)
{
    ((void (*)(void *))(A_TIMER_DESTROY | 1u))(timer);
}
