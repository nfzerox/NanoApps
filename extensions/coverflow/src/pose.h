#ifndef FLOW_LAB_POSE_H
#define FLOW_LAB_POSE_H
#include <stdint.h>
/* Lab-specific pose policy, not a recovered Apple rotation constant. */
typedef struct {
    int shown, candidate, have_time;
    uint32_t since, last_us;
} LabPose;
/* Only interactive frames can start a return. A committed fade is final. */
typedef struct {
    uint32_t since_us;
    enum { CF_EXIT_IDLE, CF_EXIT_HOLD, CF_EXIT_FADE } phase;
} CFExitPose;
enum { CF_PORTRAIT_HOLD_US = 350000, CF_EXIT_ANIM_US = 150000 };
void cf_exit_interrupt(CFExitPose *pose);
int cf_exit_update(CFExitPose *pose, uint32_t now, const int32_t xyz[3], int interactive);

int cf_gravity_in_range(int32_t x, int32_t y, int32_t z);
/* Calibrated display direction for a raw Q16 g sample; zero if ambiguous. */
int cf_landscape_direction(int32_t x, int32_t y, int32_t z);
int cf_entry_pose(LabPose *pose, const int32_t sample[3], int admission_direction);
void lab_pose_reset(LabPose *);
int lab_pose_update(LabPose *,uint32_t now_us,int32_t x,int32_t y,int32_t z,int valid,int touching);
#endif
