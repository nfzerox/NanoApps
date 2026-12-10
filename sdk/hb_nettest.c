/*
 * hb_nettest.c — see hb_nettest.h.
 */
#include "hb_sdk.h"
#include "hb_nettest.h"

#define TEST_HOST     "connectivitycheck.gstatic.com"
#define DNS_WAIT_MS   10000u       /* the stack retries on its own; this is the outer limit */
#define TCP_WAIT_MS   5000u
#define RESP_WAIT_MS  5000u
#define TLS_WAIT_MS   12000u       /* a full handshake over Bluetooth PAN, with the CPU work */

typedef enum { ST_DNS, ST_CONNECT, ST_TLS, ST_REPLY } stage_t;

static const hb_net_api_t *s_net;
static int      s_state;
static stage_t  s_stage;
static int      s_sock = -1;
static uint32_t s_t0, s_deadline, s_ip;
static char     s_text[32];
static int      s_tls = -1;      /* TLS session id, -1 when the test runs plain HTTP */
static int      s_use_tls;
static char     s_resp[16];     /* the start of the HTTP reply */
static int      s_resp_len;

static char *put(char *p, const char *s)
{
    while (*s) *p++ = *s++;
    *p = 0;
    return p;
}

static char *put_u32(char *p, uint32_t v)
{
    char t[10];
    int n = 0;
    do { t[n++] = (char)('0' + v % 10u); v /= 10u; } while (v);
    while (n) *p++ = t[--n];
    *p = 0;
    return p;
}

static void close_sock(void)
{
    if (s_tls >= 0 && s_net)
        s_net->tls_close(s_tls);
    s_tls = -1;
    if (s_sock >= 0 && s_net)
        s_net->close(s_sock);
    s_sock = -1;
}

static int finish(int state, const char *text)
{
    close_sock();
    s_state = state;
    put(s_text, text);
    return state;
}

static int expired(void) { return (int32_t)(hb_time_uptime_ms() - s_deadline) >= 0; }

static int start_tcp(void)
{
    hb_sockaddr_in_t a = hb_sockaddr(s_ip, s_use_tls ? 443 : 80);
    int r;
    close_sock();
    s_sock = s_net->socket(HB_AF_INET, HB_SOCK_STREAM, 0);
    if (s_sock < 0) return finish(HB_NETTEST_FAIL, "No socket");
    s_net->set_nonblocking(s_sock, 1);
    r = s_net->connect(s_sock, &a);
    if (r < 0 && r != -HB_EINPROGRESS && r != -HB_EALREADY)
        return finish(HB_NETTEST_FAIL, "Can't connect");
    s_stage = ST_CONNECT;
    s_deadline = hb_time_uptime_ms() + TCP_WAIT_MS;
    return HB_NETTEST_RUNNING;
}

/* ---- API ----------------------------------------------------------------- */

int hb_nettest_start(const hb_net_api_t *net)
{
    hb_net_status_t st;
    if (!net || s_state == HB_NETTEST_RUNNING)
        return -HB_EINVAL;
    net->get_status(&st);
    if (st.state != HB_NET_UP)
        return -HB_ENETDOWN;
    s_net = net;
    s_use_tls = HB_NET_HAS_TLS(net);        /* HTTPS when this netd can do TLS */
    s_tls = -1;
    s_ip = 0;
    s_t0 = hb_time_uptime_ms();
    s_stage = ST_DNS;
    s_resp_len = 0;
    s_state = HB_NETTEST_RUNNING;
    put(s_text, "Testing...");
    if (!HB_NET_HAS_RESOLVE_NB(net))
        finish(HB_NETTEST_FAIL, "No resolver");
    else
        s_deadline = hb_time_uptime_ms() + DNS_WAIT_MS;
    return 0;
}

int hb_nettest_step(void)
{
    if (s_state != HB_NETTEST_RUNNING)
        return s_state;
    if (s_stage == ST_DNS) {
        int r = s_net->resolve_nb(TEST_HOST, &s_ip);
        if (r == 0)
            return start_tcp();
        if (r != -HB_EAGAIN)
            return finish(HB_NETTEST_FAIL, "DNS failed");
        return expired() ? finish(HB_NETTEST_FAIL, "DNS timeout") : HB_NETTEST_RUNNING;
    }
    if (s_stage == ST_CONNECT) {
        hb_pollfd_t p = { s_sock, HB_POLLOUT, 0 };
        int r = s_net->poll(&p, 1, 0);
        if (r > 0 && (p.revents & (HB_POLLERR | HB_POLLHUP | HB_POLLNVAL)))
            return finish(HB_NETTEST_FAIL, "Can't connect");
        if (r > 0 && (p.revents & HB_POLLOUT)) {
            static const char req[] = "GET /generate_204 HTTP/1.1\r\n"
                                      "Host: " TEST_HOST "\r\n"
                                      "Connection: close\r\n\r\n";
            int err = 0;
            uint32_t len = sizeof err;
            s_net->getsockopt(s_sock, HB_SOL_SOCKET, HB_SO_ERROR, &err, &len);
            if (err)
                return finish(HB_NETTEST_FAIL, "Can't connect");
            (void)req;
            if (s_use_tls) {
                s_tls = s_net->tls_open(s_sock, TEST_HOST);
                if (s_tls < 0) {
                    int e = s_tls;
                    s_tls = -1;
                    return finish(HB_NETTEST_FAIL, e == -HB_ETLS_NOENT ? "TLS unavailable" : "TLS failed");
                }
                s_stage = ST_TLS;
                s_deadline = hb_time_uptime_ms() + TLS_WAIT_MS;
                return HB_NETTEST_RUNNING;
            }
            if (s_net->send(s_sock, req, sizeof req - 1, 0) < 0)
                return finish(HB_NETTEST_FAIL, "Send failed");
            s_stage = ST_REPLY;
            s_deadline = hb_time_uptime_ms() + RESP_WAIT_MS;
            return HB_NETTEST_RUNNING;
        }
        if (expired())
            return finish(HB_NETTEST_FAIL, "Can't connect");
        return HB_NETTEST_RUNNING;
    }
    if (s_stage == ST_TLS) {
        static const char req[] = "GET /generate_204 HTTP/1.1\r\n"
                                  "Host: " TEST_HOST "\r\n"
                                  "Connection: close\r\n\r\n";
        int r;
        r = s_net->tls_handshake(s_tls);
        if (r == 0) {
            if (s_net->tls_send(s_tls, req, sizeof req - 1) < 0)
                return finish(HB_NETTEST_FAIL, "Send failed");
            s_stage = ST_REPLY;
            s_deadline = hb_time_uptime_ms() + RESP_WAIT_MS;
            return HB_NETTEST_RUNNING;
        }
        if (r == -HB_EAGAIN)
            return expired() ? finish(HB_NETTEST_FAIL, "TLS timeout") : HB_NETTEST_RUNNING;
        return finish(HB_NETTEST_FAIL, r == -HB_ETLS_TIME ? "Check date & time"
                                       : r == -HB_ETLS_CERT ? "Certificate rejected"
                                       : r == -HB_ENOMEM ? "TLS out of memory" : "TLS failed");
    }
    {   /* ST_REPLY: collect the first 12 bytes ("HTTP/1.1 204") */
        int n = s_tls >= 0 ? s_net->tls_recv(s_tls, s_resp + s_resp_len, 12 - s_resp_len)
                           : s_net->recv(s_sock, s_resp + s_resp_len, 12 - s_resp_len, 0);
        if (n > 0)
            s_resp_len += n;
        if (s_resp_len >= 12) {
            if (s_resp[9] == '2' && s_resp[10] == '0' && s_resp[11] == '4') {
                char *p = put(s_text, "OK, ");
                if (s_tls >= 0) {
                    hb_tls_info_t ti;
                    if (s_net->tls_info(s_tls, &ti) == 0) {
                        p = put(p, ti.version == HB_TLS_VERSION_13 ? "TLS 1.3" : "TLS 1.2");
                        p = put(p, ti.resumed ? " resumed, " : ", ");
                    }
                }
                p = put_u32(p, hb_time_uptime_ms() - s_t0);
                put(p, " ms");
                s_state = HB_NETTEST_OK;
            } else {
                char *p = put(s_text, "HTTP ");
                p[0] = s_resp[9]; p[1] = s_resp[10]; p[2] = s_resp[11]; p[3] = 0;
                s_state = HB_NETTEST_WARN;
            }
            close_sock();
            return s_state;
        }
        if ((n < 0 && n != -HB_EAGAIN) || n == 0)
            return finish(HB_NETTEST_FAIL, "No reply");
        if (expired())
            return finish(HB_NETTEST_FAIL, "No reply");
        return HB_NETTEST_RUNNING;
    }
}

int hb_nettest_state(void) { return s_state; }

const char *hb_nettest_text(void)
{
    return s_state == HB_NETTEST_IDLE ? "" : s_text;
}

void hb_nettest_cancel(void)
{
    close_sock();
    s_state = HB_NETTEST_IDLE;
    s_text[0] = 0;
}
