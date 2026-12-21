#include "flow_core.h"

static float ab(float x) { return x < 0 ? -x : x; }
static float clamp(float x, float a, float b) { return x < a ? a : x > b ? b : x; }
static int nearest(const CFState *s) {
    int n = (int)(s->position + .5f);
    return n < 0 ? 0 : n >= s->count ? (s->count ? s->count - 1 : 0) : n;
}
static float smooth(float x) { x = clamp(x, 0, 1); return x*x*(3-2*x); }
/* Angle is at most 65 degrees. No libm, allocation, filesystem, or OS calls. */
static float sn(float x) { float q=x*x; return x*(1-q*(1.f/6-q*(1.f/120-q/5040))); }
static float cs(float x) { float q=x*x; return 1-q*(.5f-q*(1.f/24-q*(1.f/720-q/40320))); }

uint32_t cf_entry_frame_age(CFEntryClock *clock, uint32_t now_us)
{
    if (!clock->started) {
        clock->start_us = now_us;
        clock->started = 1;
    }
    if (clock->complete) return CF_ENTRY_GUARD_US;
    uint32_t age = now_us - clock->start_us;
    if (age < CF_ENTRY_GUARD_US) return age;
    clock->complete = 1;
    return CF_ENTRY_GUARD_US;
}

void cf_reset(CFState *s, int count) {
    CFState empty = {0}; *s = empty;
    s->count = count >= 0 && count <= CF_MAX_ALBUMS ? count : 0;
    s->open_request = -1;
}

void cf_seek(CFState *s, int index) {
    if (!s->count) return;
    s->target = clamp((float)index, 0, (float)s->count-1);
}

void cf_project(const CFVertex *v, float *x, float *y, float *w) {
    float den=600-v->z;
    *x=216+600*v->x/den; *y=120-600*v->y/den; *w=den/600;
}

void cf_quad(const CFState *s, int index, int reflection, CFVertex out[4]) {
    float d=index-s->position, a=ab(d), t=smooth(a);
    float angle=(d<0?1.f:-1.f)*1.134464014f*t;
    float cx=(d<0?-1.f:1.f)*(a<=1?125*a:125+42*(a-1));
    float depth=-72*t-12*(a>1?a-1:0), c=cs(angle), n=sn(angle);
    for (int k=0;k<4;k++) {
        float x=(k==1||k==2)?73.f:-73.f;
        float y=k<2?93.f:-53.f;
        out[k].x=cx+x*c; out[k].z=depth-x*n;
        out[k].u=(k==1||k==2)?1.f:0.f;
        if (reflection) {
            out[k].y=k<2?-53.f:-126.f;
            out[k].v=k<2?1.f:.5f;
            out[k].alpha=k<2?.30f:0;
        } else {
            out[k].y=y; out[k].v=k<2?0:1;
            out[k].alpha=1-.26f*t;
        }
    }
}

int cf_visible(const CFState *s, int indices[CF_CACHE_SLOTS]) {
    int mid=nearest(s), n=0;
    for (int i=mid-2;i<=mid+2;i++)
        if (i>=0 && i<s->count) indices[n++]=i;
    /* Painter order. Reflection and cover share identical bottom-edge geometry. */
    for (int i=0;i<n;i++) for(int j=i+1;j<n;j++)
        if (ab(indices[i]-s->position)<ab(indices[j]-s->position)) {
            int tmp=indices[i]; indices[i]=indices[j]; indices[j]=tmp;
        }
    return n;
}

static int hit(const CFState *s, int i, float x, float y) {
    CFVertex q[4]; float px[4],py[4],w;
    cf_quad(s,i,0,q);
    for(int k=0;k<4;k++) cf_project(q+k,px+k,py+k,&w);
    int positive=0,negative=0;
    for(int k=0;k<4;k++) {
        int j=(k+1)%4; float c=(px[j]-px[k])*(y-py[k])-(py[j]-py[k])*(x-px[k]);
        if(c>.001f) positive=1;
        if(c<-.001f) negative=1;
        if(positive && negative) return 0;
    }
    return 1;
}

void cf_cancel(CFState *s) {
    s->pressed=0; s->axis=0; s->braking=1; s->velocity=0; s->open_request=-1;
    cf_seek(s,nearest(s));
}

void cf_touch(CFState *s, float x, float y, int down, float now) {
    if (!s->count || !(x>=-1000 && x<=1500 && y>=-1000 && y<=1500 && now>=0 && now<=1e7f)) return;
    if (down && !s->pressed) {
        s->pressed=1; s->axis=0; s->down_x=s->last_x=x; s->down_y=y;
        s->anchor=s->position; s->last_t=s->last_motion_t=now;
        s->braking=ab(s->velocity)>.2f || ab(s->position-s->target)>.035f;
        s->velocity=0; s->target=s->position;
    } else if (down) {
        float dx=x-s->down_x,dy=y-s->down_y;
        if (!s->axis && (ab(dx)>6 || ab(dy)>6)) s->axis=ab(dx)>=ab(dy)?1:2;
        if (s->axis==1) {
            float p=s->anchor-dx/90;
            if (p<0) p*=.22f;
            if (p>s->count-1) p=(s->count-1)+(p-(s->count-1))*.22f;
            s->position=clamp(p,-.28f,(float)s->count-1+.28f);
            float dt=now-s->last_t;
            if (dt>.001f && dt<.25f && x!=s->last_x) {
                float v=clamp((s->last_x-x)/(90*dt),-12,12);
                s->velocity=.45f*s->velocity+.55f*v; s->last_motion_t=now;
            }
        }
        s->last_x=x; s->last_t=now;
    } else if (s->pressed) {
        s->pressed=0;
        if (s->axis==1) {
            if (now-s->last_motion_t>.08f) s->velocity=0;
            cf_seek(s,(int)(clamp(s->position+s->velocity*.12f,0,(float)s->count-1)+.5f));
        } else {
            s->velocity=0; cf_seek(s,nearest(s));
            if (!s->axis && !s->braking) {
                int ids[CF_CACHE_SLOTS],n=cf_visible(s,ids);
                for(int k=n-1;k>=0;k--) if(hit(s,ids[k],x,y)) {
                    if(ids[k]==nearest(s) && ab(s->position-ids[k])<.04f) s->open_request=ids[k];
                    else cf_seek(s,ids[k]);
                    break;
                }
            }
        }
    }
    s->selected=nearest(s);
}

void cf_tick(CFState *s, float dt) {
    if(s->pressed || !s->count || !(dt>0 && dt<100)) return;
    dt=clamp(dt,0,.1f);
    while(dt>0) {
        float h=dt>.008333334f?.008333334f:dt; dt-=h;
        s->velocity+=(150*(s->target-s->position)-25*s->velocity)*h;
        s->position+=s->velocity*h;
        s->position=clamp(s->position,-.28f,(float)s->count-1+.28f);
    }
    if(ab(s->target-s->position)<.0005f && ab(s->velocity)<.005f) {
        s->position=s->target; s->velocity=0;
    }
    s->selected=nearest(s);
}

int cf_take_open_request(CFState *s) { int i=s->open_request; s->open_request=-1; return i; }
