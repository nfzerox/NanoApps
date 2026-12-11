/*
 * hb_nettest — a connectivity check that never blocks the UI: DNS lookup of a
 * well-known host through netd's resolver, then "GET /generate_204" over TCP, each step polled
 * without waiting. With a TLS-capable netd it is HTTPS: the check then also proves
 * certificate validation and the iPod's clock. Call hb_nettest_step() from a timer or frame callback (about
 * once a second is enough) until the state leaves HB_NETTEST_RUNNING.
 *
 *     hb_nettest_start(net);
 *     ...every tick: if (hb_nettest_step() != HB_NETTEST_RUNNING) show(hb_nettest_text());
 *
 * One test at a time, from the UI task. The sockets belong to the caller, so a
 * caller that goes away mid-test must hb_nettest_cancel().
 */
#ifndef HB_NETTEST_H
#define HB_NETTEST_H

#include "hb_net.h"

typedef enum {
    HB_NETTEST_IDLE = 0,
    HB_NETTEST_RUNNING,
    HB_NETTEST_OK,       /* the 204 came back: the internet is reachable */
    HB_NETTEST_WARN,     /* something answered, but not with 204 (captive portal, proxy) */
    HB_NETTEST_FAIL,
} hb_nettest_state_t;

/* Begin a test. Returns 0, or a negative HB_E* code when one is already running
 * or the link is not up. */
int hb_nettest_start(const hb_net_api_t *net);

/* Advance the test as far as it can go without waiting; returns the state. */
int hb_nettest_step(void);

int hb_nettest_state(void);

/* Short text for the current state, at most 31 characters: "Testing...",
 * "OK, TLS 1.3, 240 ms", "DNS failed", "HTTP 302", ... ("" when idle). */
const char *hb_nettest_text(void);

/* Stop a running test, close its sockets and go idle. */
void hb_nettest_cancel(void);

#endif
