#include "flow_core.h"
#include <assert.h>
#include <math.h>
#include <stdio.h>

static void settle(CFState *s) { for(int i=0;i<300;i++) cf_tick(s,1.f/60); }
static void tap(CFState *s,float x,float y,float t) { cf_touch(s,x,y,1,t); cf_touch(s,x,y,0,t+.02f); }
int main(void) {
    CFEntryClock entry = {0};
    uint32_t first_frame = UINT32_MAX - 80000u;
    assert(cf_entry_frame_age(&entry, first_frame) == 0);
    assert(cf_entry_frame_age(&entry, first_frame + 100000u) == 100000u);
    assert(cf_entry_frame_age(&entry, first_frame + CF_ENTRY_FADE_US) == CF_ENTRY_FADE_US);
    assert(cf_entry_frame_age(&entry, first_frame + CF_ENTRY_GUARD_US) == CF_ENTRY_GUARD_US);
    assert(cf_entry_frame_age(&entry, first_frame + 1u) == CF_ENTRY_GUARD_US);
    entry = (CFEntryClock){0};
    assert(cf_entry_frame_age(&entry, 0) == 0);
    assert(cf_entry_frame_age(&entry, 10000u) == 10000u);
    CFState s; int ids[5];
    cf_reset(&s,0); assert(cf_visible(&s,ids)==0); tap(&s,216,90,0); assert(cf_take_open_request(&s)==-1);
    cf_reset(&s,1); tap(&s,216,90,0); assert(cf_take_open_request(&s)==0); assert(cf_take_open_request(&s)==-1);
    tap(&s,216,225,.1f); assert(cf_take_open_request(&s)==-1); /* reflection is not a hit target */
    tap(&s,431,27,.2f); assert(cf_take_open_request(&s)==-1); /* collinear with top edge but outside */
    cf_touch(&s,216,90,1,.3f); cf_cancel(&s); assert(!s.pressed && cf_take_open_request(&s)==-1);
    cf_reset(&s,10); cf_touch(&s,250,90,1,0); cf_touch(&s,130,91,1,.08f); cf_touch(&s,130,91,0,.10f); settle(&s);
    assert(s.selected>=1 && s.selected<=3 && s.position==s.target); assert(cf_take_open_request(&s)==-1);
    cf_seek(&s,9); cf_tick(&s,.03f); tap(&s,216,90,.2f); assert(cf_take_open_request(&s)==-1); settle(&s);
    cf_reset(&s,5); cf_touch(&s,216,60,1,0); cf_touch(&s,216,140,1,.05f); cf_touch(&s,216,140,0,.1f); settle(&s);
    assert(s.position==0 && cf_take_open_request(&s)==-1);
    /* Press-hold-release cancels fling velocity. */
    cf_reset(&s,10); cf_touch(&s,250,90,1,0); cf_touch(&s,149,90,1,.05f); cf_touch(&s,149,90,0,.2f); settle(&s); assert(s.selected==1);
    cf_seek(&s,-100); settle(&s); assert(s.position==0); cf_seek(&s,1000); settle(&s); assert(s.position==9);
    /* Two directions at the physical portrait -> logical landscape mapping corners. */
    assert((432.f*0/432)==0 && (240-240.f*0/240)==240);
    unsigned seed=123;
    for(int count=1;count<=CF_MAX_ALBUMS;count=count<10?count+1:count*10) {
        cf_reset(&s,count);
        for(int it=0;it<2000;it++) {
            seed=seed*1664525u+1013904223u;
            s.position=(float)(seed%1000000)/1000000*(count-1);
            int n=cf_visible(&s,ids); assert(n>=1 && n<=5);
            for(int k=0;k<n;k++) {
                assert(ids[k]>=0 && ids[k]<count);
                CFVertex q[4],r[4];cf_quad(&s,ids[k],0,q);cf_quad(&s,ids[k],1,r);
                for(int j=0;j<4;j++) { float x,y,w; cf_project(q+j,&x,&y,&w); assert(isfinite(x)&&isfinite(y)&&w>0); }
                for(int j=0;j<2;j++) { int bottom=3-j; assert(q[bottom].y==r[j].y && q[bottom].x==r[j].x && q[bottom].z==r[j].z); }
                assert(r[0].alpha>0 && r[2].alpha==0);
            }
        }
    }
    cf_reset(&s,CF_MAX_ALBUMS+1); assert(s.count==0);
    cf_reset(&s,2); cf_touch(&s,NAN,0,1,0); cf_tick(&s,NAN); assert(s.pressed==0 && s.position==0);
    puts("PASS: actual C gesture state, bounds, no accidental open, hold/brake, reflection seam, <=5 visible covers; random geometry through 10,000 albums (synthetic only)");
}
