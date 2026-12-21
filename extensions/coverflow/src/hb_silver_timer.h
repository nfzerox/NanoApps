#ifndef HB_SILVER_TIMER_H
#define HB_SILVER_TIMER_H

#include <stdint.h>

/* One-shot event-server timer for a live Silver message receiver (39A10023).
 * Store at a stable address. Open, arm, stop and close on the UI task.
 * Close before destroying the receiver. A queued notice can outlive stop. */
typedef struct { _Alignas(8) uint8_t storage[128]; } hb_silver_timer_t;
void hb_silver_timer_open(hb_silver_timer_t *timer, void *receiver);
void hb_silver_timer_arm(hb_silver_timer_t *timer, unsigned milliseconds);
void hb_silver_timer_stop(hb_silver_timer_t *timer);
void hb_silver_timer_close(hb_silver_timer_t *timer);

#endif
