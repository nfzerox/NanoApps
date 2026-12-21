#ifndef HB_SILVER_TIMER_ADDRS_H
#define HB_SILVER_TIMER_ADDRS_H

#define A_TIMER_CTOR       0x0841bdd0u   /* OS timer object ctor (timer, then 3 ptrs we pass) */
#define A_TIMER_SET        0x0841cd7au   /* event server set timer(t, longlong ms)  */
#define A_TIMER_START      0x0842484cu   /* event server start timer(t)             */
#define A_TIMER_STOP       0x0841c42cu   /* event server stop timer(t)              */
#define A_TIMER_DESTROY    0x0841cd68u   /* event server destroy timer(t), unregister */

#endif
