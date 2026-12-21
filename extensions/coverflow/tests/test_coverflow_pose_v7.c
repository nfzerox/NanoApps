#include "pose.h"
#include <assert.h>
#include <limits.h>

int main(void) {
    const int32_t upright[3] = {0, 65536, 0}, spike[3] = {0, INT_MIN, 0};
    CFExitPose exit_pose = {0};
    for (int i = 0; i < 3; ++i) {
        assert(!cf_exit_update(&exit_pose, 0, upright, 1));
        assert(exit_pose.phase == CF_EXIT_HOLD);
        if (i == 0) cf_exit_interrupt(&exit_pose);
        if (i == 1) assert(!cf_exit_update(&exit_pose, 350000, upright, 0));
        if (i == 2) assert(!cf_exit_update(&exit_pose, 350000, spike, 1));
        assert(exit_pose.phase == CF_EXIT_IDLE);
    }
    /* Zero is a valid timestamp both at first sample and at fade start. */
    assert(!cf_exit_update(&exit_pose, 0u - 350000u, upright, 1));
    assert(!cf_exit_update(&exit_pose, UINT_MAX, upright, 1));
    assert(exit_pose.phase == CF_EXIT_HOLD);
    assert(!cf_exit_update(&exit_pose, 0, upright, 1));
    cf_exit_interrupt(&exit_pose);
    assert(exit_pose.phase == CF_EXIT_FADE);
    assert(!cf_exit_update(&exit_pose, 149999, spike, 0));
    assert(cf_exit_update(&exit_pose, 150000, upright, 1));

    LabPose p;
    const int32_t left[3] = {65536, 0, 0}, right[3] = {-65536, 0, 0};
    const int32_t flat[3] = {0, 0, 65536};
    assert(cf_entry_pose(&p, left, 1) == -1 && p.shown == p.candidate);
    assert(cf_entry_pose(&p, right, -1) == 1 && p.shown == p.candidate);
    assert(cf_entry_pose(&p, flat, -1) == -1);
    assert(cf_entry_pose(&p, flat, 1) == 1);
    lab_pose_reset(&p);
    /* Physical v6 feedback calibrates positive X to GL -90 and negative to +90. */
    assert(lab_pose_update(&p,0,45056,6144,57344,1,0)==1);
    assert(lab_pose_update(&p,200000,45056,6144,57344,1,0)==1);
    assert(lab_pose_update(&p,300000,45056,6144,57344,1,0)==-1);
    assert(lab_pose_update(&p,400000,-57344,2048,36864,1,1)==-1);
    assert(lab_pose_update(&p,800000,-57344,2048,36864,1,1)==-1);
    assert(lab_pose_update(&p,810000,-57344,2048,36864,1,0)==1);
    assert(lab_pose_update(&p,900000,0,0,65536,1,0)==1);
    assert(lab_pose_update(&p,1000000,0,65536,0,1,0)==1);
    assert(lab_pose_update(&p,1100000,65536,0,0,1,0)==1);
    assert(lab_pose_update(&p,1200000,65536,0,0,0,0)==1);
    assert(lab_pose_update(&p,1500000,65536,0,0,1,0)==1);
    assert(lab_pose_update(&p,1800000,65536,0,0,1,0)==-1);
    assert(lab_pose_update(&p,1900000,-65536,0,0,1,0)==-1);
    assert(lab_pose_update(&p,5000000,-65536,0,0,1,0)==-1);
    assert(lab_pose_update(&p,5300000,-65536,0,0,1,0)==1);
    assert(lab_pose_update(&p,5400000,INT_MIN,INT_MIN,INT_MIN,1,0)==1);
    assert(lab_pose_update(&p,5500000,INT_MAX,0,0,1,0)==1);
    assert(lab_pose_update(&p,5600000,65536,0,131073,1,0)==1);
    assert(lab_pose_update(&p,5700000,0,0,0,1,0)==1);
    lab_pose_reset(&p);uint32_t start=0xffff0000u;
    assert(lab_pose_update(&p,start,65536,0,0,1,0)==1);
    assert(lab_pose_update(&p,start+300000u,65536,0,0,1,0)==-1);
    return 0;
}
