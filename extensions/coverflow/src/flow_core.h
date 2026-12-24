#ifndef COVERFLOW_LAB_CORE_H
#define COVERFLOW_LAB_CORE_H

#include <stdint.h>

#define CF_WIDTH 432
#define CF_HEIGHT 240
#define CF_CACHE_SLOTS 5
#define CF_MAX_ALBUMS 10000

typedef struct {
    int count, selected, pressed, axis, braking, open_request;
    float position, target, velocity, down_x, down_y, anchor, last_x;
    float last_t, last_motion_t;
} CFState;

typedef struct { float x, y, z, u, v, alpha; } CFVertex;

/* Starts at the first drawable frame. The renderer uses the first 200 ms
 * for the fade and enables portrait dismissal after the entry guard. */
enum { CF_ENTRY_FADE_US = 200000, CF_ENTRY_GUARD_US = 600000 };
typedef struct {
    uint32_t start_us;
    int started, complete;
} CFEntryClock;
uint32_t cf_entry_frame_age(CFEntryClock *clock, uint32_t now_us);

void cf_reset(CFState *s, int count);
void cf_touch(CFState *s, float x, float y, int down, float now);
void cf_cancel(CFState *s);
void cf_tick(CFState *s, float dt);
void cf_seek(CFState *s, int index);
int cf_visible(const CFState *s, int indices[CF_CACHE_SLOTS]);
void cf_quad(const CFState *s, int index, int reflection, CFVertex out[4]);
void cf_project(const CFVertex *v, float *x, float *y, float *w);
int cf_take_open_request(CFState *s);

#endif
