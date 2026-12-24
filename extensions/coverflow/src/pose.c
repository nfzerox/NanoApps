#include "pose.h"

static int64_t magnitude(int32_t x) { return x<0?-(int64_t)x:x; }
int cf_gravity_in_range(int32_t x, int32_t y, int32_t z) {
    int64_t ax=magnitude(x),ay=magnitude(y),az=magnitude(z);
    /* Q16 g magnitude. Heading is classified separately. */
    if(ax>131072 || ay>131072 || az>131072) return 0;
    int64_t norm=ax*ax+ay*ay+az*az;
    return norm >= 32768LL*32768 && norm <= 111411LL*111411;
}

void cf_exit_interrupt(CFExitPose *pose)
{
    if (pose->phase == CF_EXIT_HOLD) pose->phase = CF_EXIT_IDLE;
}

int cf_exit_update(CFExitPose *pose, uint32_t now, const int32_t xyz[3], int interactive)
{
    if (pose->phase == CF_EXIT_FADE)
        return now - pose->since_us >= CF_EXIT_ANIM_US;
    if (!interactive || !cf_gravity_in_range(xyz[0], xyz[1], xyz[2]) ||
        magnitude(xyz[1]) <= 28000 || magnitude(xyz[1]) <= magnitude(xyz[0]) + 10000) {
        cf_exit_interrupt(pose);
    } else if (pose->phase == CF_EXIT_IDLE) {
        pose->phase = CF_EXIT_HOLD;
        pose->since_us = now;
    } else if (now - pose->since_us >= CF_PORTRAIT_HOLD_US) {
        pose->phase = CF_EXIT_FADE;
        pose->since_us = now;
    }
    return 0;
}

int cf_landscape_direction(int32_t x,int32_t y,int32_t z) {
    if (!cf_gravity_in_range(x, y, z)) return 0;
    int64_t ax = magnitude(x), ay = magnitude(y);
    if(ax<24000 || ax<ay+8000) return 0;
    /* Physical v6 test: positive-X requires GLES -90, negative-X +90.
     * This is a sensor-to-display calibration, not a touch-coordinate change. */
    return x>0?-1:1;
}
int cf_entry_pose(LabPose *pose, const int32_t sample[3], int admission_direction)
{
    int direction = cf_landscape_direction(sample[0], sample[1], sample[2]);
    if (!direction) direction = admission_direction == -1 ? -1 : 1;
    *pose = (LabPose){.shown = direction, .candidate = direction};
    return direction;
}

void lab_pose_reset(LabPose *p) { *p=(LabPose){.shown=1}; }
int lab_pose_update(LabPose *p,uint32_t now,int32_t x,int32_t y,int32_t z,int valid,int touching) {
    if(p->have_time && (uint32_t)(now-p->last_us)>1000000u) p->candidate=0;
    p->last_us=now;p->have_time=1;
    int wanted=valid?cf_landscape_direction(x,y,z):0;
    if(!wanted) p->candidate=0;
    else if(wanted!=p->candidate) { p->candidate=wanted;p->since=now; }
    else if(!touching && (uint32_t)(now-p->since)>=300000u) p->shown=wanted;
    return p->shown;
}
