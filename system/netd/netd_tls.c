/*
 * netd_tls.c — TLS 1.3 / 1.2 client sessions over netd's lwIP sockets.
 *
 * Tuned for the iPod nano 7G (see port/netd_mbedtls_config.h):
 *   - cipher preference: ChaCha20-Poly1305 first (no AES hardware), then AES-GCM;
 *     groups: X25519, P-256, P-384.
 *   - all Mbed TLS memory comes from one static arena (no OS heap, no fragmentation);
 *     its high-water mark is logged (TLSMEM; 59 KB for a Google handshake).
 *   - the crypto runs on the caller's stack: it peaks at about 3 KB. (A private stack
 *     crashed the OS, which works out the running task from the stack pointer.)
 *   - the root list is parsed once, without copying the DER (it stays in flash).
 *
 * Everything here runs on the caller's (UI) task, one call at a time.
 */
#include "lwip/sockets.h"

#include "mbedtls/ssl.h"
#include "mbedtls/x509_crt.h"
#include "mbedtls/error.h"
#include "mbedtls/platform.h"
#include "mbedtls/memory_buffer_alloc.h"
#include "mbedtls/entropy.h"
#include "psa/crypto.h"
#include "mbedtls/psa_util.h"
#include "mbedtls/platform_time.h"

#include "netd_tls.h"
#include "netd_log.h"
#include "fw.h"

#define TLS_ARENA_BYTES   (144 * 1024)
#define HOST_MAX          64            /* longest host name kept for session resumption */
#define SESSION_CACHE     3
#define EXTRA_ROOTS_PATH  "/Data/Tethering/roots.pem"
#define EXTRA_ROOTS_MAX   (32 * 1024)
#define MIN_VALID_UNIX    1735689600u   /* 2025-01-01: an earlier clock was never set */
#define TIME_SLACK_S      86400u        /* the OS gives local time; allow a day either way */
#define NET_SEND_FAILED   (-0x004E)     /* Mbed TLS net_sockets.h values (that module is not built) */
#define NET_RECV_FAILED   (-0x004C)

typedef struct {
    uint8_t              used;
    uint8_t              done;          /* handshake finished */
    uint8_t              offered;       /* a saved session was offered to the server */
    uint8_t              verified;      /* a certificate chain was checked (not a resumption) */
    char                 host[HOST_MAX];
    int                  sock;
    mbedtls_ssl_context  ssl;
    hb_tls_info_t        info;
} tls_session_t;

static const hb_netd_host_t *s_host;
static uint8_t  s_arena[TLS_ARENA_BYTES] __attribute__((aligned(8)));
static uint8_t  s_busy, s_ready, s_failed;
static mbedtls_ssl_config s_conf;
static mbedtls_x509_crt   s_ca;
static tls_session_t      s_sess[HB_TLS_MAX];
static tls_session_t     *s_cur;        /* the session whose handshake is running */

/* Sessions saved for resumption, one per host, least recently stored replaced first. */
typedef struct {
    uint8_t             used;
    char                host[HOST_MAX];
    uint32_t            stamp;
    mbedtls_ssl_session sess;
} cached_t;
static cached_t  s_cache[SESSION_CACHE];
static uint32_t  s_stamp;

/* Mbed TLS platform clocks (netd_mbedtls_config.h): a monotonic millisecond count that
 * survives fw_now_ms()'s 32-bit wrap, and the iPod's calendar time. */
mbedtls_ms_time_t mbedtls_ms_time(void)
{
    static uint32_t last, wraps;
    uint32_t now = fw_now_ms();
    if (now < last)
        wraps++;
    last = now;
    return ((mbedtls_ms_time_t)wraps << 32) | now;
}

long long netd_time(long long *t)
{
    long long now = s_host && s_host->version >= 2 && s_host->unix_time ? s_host->unix_time() : 0;
    if (t)
        *t = now;
    return now;
}

void netd_tls_set_host(const hb_netd_host_t *host) { s_host = host; }

/* ---- Entropy: the resident gathers physical noise; no source means no TLS ---------- */

int mbedtls_hardware_poll(void *data, unsigned char *output, size_t len, size_t *olen)
{
    (void)data;
    NETD_LOG("TLSENT  ", (uint32_t)len, 0);
    *olen = 0;
    if (!s_host || s_host->version < 2 || !s_host->entropy)
        return MBEDTLS_ERR_ENTROPY_SOURCE_FAILED;
    s_host->entropy(output, (uint32_t)len);
    *olen = len;
    return 0;
}

/* ---- Running Mbed TLS on our own stack --------------------------------------------- */

static uint32_t arena_peak(void)
{
    size_t used = 0, blocks = 0;
    mbedtls_memory_buffer_alloc_max_get(&used, &blocks);
    return (uint32_t)used;
}

/* ---- Certificate dates --------------------------------------------------------------- */

static int32_t days_from_civil(int32_t y, int32_t m, int32_t d)
{
    int32_t era, yoe, doy, doe;
    y -= m <= 2;
    era = (y >= 0 ? y : y - 399) / 400;
    yoe = y - era * 400;
    doy = (153 * (m + (m > 2 ? -3 : 9)) + 2) / 5 + d - 1;
    doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
    return era * 146097 + doe - 719468;
}

static uint32_t x509_unix(const mbedtls_x509_time *t)
{
    int32_t days = days_from_civil(t->year, t->mon, t->day);
    return days < 0 ? 0 : (uint32_t)days * 86400u + (uint32_t)t->hour * 3600u +
                              (uint32_t)t->min * 60u + (uint32_t)t->sec;
}

/* Mbed TLS cannot read our clock, so the dates of every certificate in the chain are
 * checked here. An unset clock fails the check (a wrong date makes every
 * certificate look expired or not yet valid). */
static int verify_cb(void *ctx, mbedtls_x509_crt *crt, int depth, uint32_t *flags)
{
    uint32_t now = s_host && s_host->version >= 2 && s_host->unix_time ? s_host->unix_time() : 0;
    (void)ctx; (void)depth;
    if (s_cur)
        s_cur->verified = 1;
    if (now < MIN_VALID_UNIX) {
        *flags |= MBEDTLS_X509_BADCERT_FUTURE;
        return 0;
    }
    if (now + TIME_SLACK_S < x509_unix(&crt->valid_from))
        *flags |= MBEDTLS_X509_BADCERT_FUTURE;
    if (now > x509_unix(&crt->valid_to) + TIME_SLACK_S)
        *flags |= MBEDTLS_X509_BADCERT_EXPIRED;
    return 0;
}

/* ---- Socket I/O for Mbed TLS --------------------------------------------------------- */

static int bio_send(void *ctx, const unsigned char *buf, size_t len)
{
    tls_session_t *t = ctx;
    int r = lwip_send(t->sock, buf, len, 0);
    if (r >= 0)
        return r;
    return netd_errno == EAGAIN ? MBEDTLS_ERR_SSL_WANT_WRITE : NET_SEND_FAILED;
}

static int bio_recv(void *ctx, unsigned char *buf, size_t len)
{
    tls_session_t *t = ctx;
    int r = lwip_recv(t->sock, buf, len, 0);
    if (r >= 0)
        return r;
    return netd_errno == EAGAIN ? MBEDTLS_ERR_SSL_WANT_READ : NET_RECV_FAILED;
}

/* ---- One-time setup ------------------------------------------------------------------- */

/* TLS 1.3 first: ChaCha is fastest here, then AES-GCM; TLS 1.2 ECDHE with the same. */
static const int s_suites[] = {
    MBEDTLS_TLS1_3_CHACHA20_POLY1305_SHA256,
    MBEDTLS_TLS1_3_AES_128_GCM_SHA256,
    MBEDTLS_TLS1_3_AES_256_GCM_SHA384,
    MBEDTLS_TLS_ECDHE_ECDSA_WITH_CHACHA20_POLY1305_SHA256,
    MBEDTLS_TLS_ECDHE_RSA_WITH_CHACHA20_POLY1305_SHA256,
    MBEDTLS_TLS_ECDHE_ECDSA_WITH_AES_128_GCM_SHA256,
    MBEDTLS_TLS_ECDHE_RSA_WITH_AES_128_GCM_SHA256,
    MBEDTLS_TLS_ECDHE_ECDSA_WITH_AES_256_GCM_SHA384,
    MBEDTLS_TLS_ECDHE_RSA_WITH_AES_256_GCM_SHA384,
    0
};
static const uint16_t s_groups[] = {
    MBEDTLS_SSL_IANA_TLS_GROUP_X25519,
    MBEDTLS_SSL_IANA_TLS_GROUP_SECP256R1,
    MBEDTLS_SSL_IANA_TLS_GROUP_SECP384R1,
    MBEDTLS_SSL_IANA_TLS_GROUP_NONE
};

/* Roots the user added: PEM certificates in /Data/Tethering/roots.pem. A bad certificate
 * is skipped; the embedded list stays in force either way. */
static void load_extra_roots(void)
{
    unsigned char *buf;
    uint32_t n;
    int bad;
    if (!s_host || s_host->version < 3 || !s_host->read_file)
        return;
    buf = mbedtls_calloc(1, EXTRA_ROOTS_MAX + 1);
    if (!buf)
        return;
    n = s_host->read_file(EXTRA_ROOTS_PATH, buf, EXTRA_ROOTS_MAX);
    if (n) {
        bad = mbedtls_x509_crt_parse(&s_ca, buf, n + 1);
        NETD_LOG("TLSXROOT", n, (uint32_t)bad);
    }
    mbedtls_free(buf);
}

static int setup_task(void *unused)
{
    unsigned i, ok = 0;
    (void)unused;
    mbedtls_memory_buffer_alloc_init(s_arena, sizeof s_arena);
    if (psa_crypto_init() != PSA_SUCCESS)
        return -1;
    mbedtls_ssl_config_init(&s_conf);
    if (mbedtls_ssl_config_defaults(&s_conf, MBEDTLS_SSL_IS_CLIENT, MBEDTLS_SSL_TRANSPORT_STREAM,
                                    MBEDTLS_SSL_PRESET_DEFAULT) != 0)
        return -2;
    mbedtls_ssl_conf_rng(&s_conf, mbedtls_psa_get_random, MBEDTLS_PSA_RANDOM_STATE);
    mbedtls_ssl_conf_min_tls_version(&s_conf, MBEDTLS_SSL_VERSION_TLS1_2);
    mbedtls_ssl_conf_max_tls_version(&s_conf, MBEDTLS_SSL_VERSION_TLS1_3);
    mbedtls_ssl_conf_ciphersuites(&s_conf, s_suites);
    mbedtls_ssl_conf_groups(&s_conf, s_groups);
    mbedtls_ssl_conf_session_tickets(&s_conf, MBEDTLS_SSL_SESSION_TICKETS_ENABLED);
    mbedtls_ssl_conf_tls13_enable_signal_new_session_tickets(
        &s_conf, MBEDTLS_SSL_TLS1_3_SIGNAL_NEW_SESSION_TICKETS_ENABLED);   /* read_task saves them */
    mbedtls_ssl_conf_authmode(&s_conf, MBEDTLS_SSL_VERIFY_REQUIRED);
    mbedtls_ssl_conf_verify(&s_conf, verify_cb, NULL);
    mbedtls_x509_crt_init(&s_ca);
    for (i = 0; i < netd_tls_root_count; i++) {
        int pr;
        pr = mbedtls_x509_crt_parse_der_nocopy(&s_ca, netd_tls_roots[i].der, netd_tls_roots[i].len);
        if (pr == 0)
            ok++;
    }
    load_extra_roots();
    mbedtls_ssl_conf_ca_chain(&s_conf, &s_ca, NULL);
    NETD_LOG("TLSROOTS", ok, netd_tls_root_count);
    return ok ? 0 : -3;
}

static int ensure_ready(void)
{
    int r_setup;
    if (s_ready)
        return 0;
    if (s_failed)
        return -HB_ETLS_NOENT;
    r_setup = setup_task(NULL);
    if (r_setup != 0) {
        s_failed = 1;
        NETD_LOG("TLSINIT ", 0, 0);
        return -HB_ETLS_NOENT;
    }
    s_ready = 1;
    NETD_LOG("TLSINIT ", 1, arena_peak());
    return 0;
}

/* ---- Mapping Mbed TLS results ----------------------------------------------------------- */

static void remember(tls_session_t *t, int ret)
{
    static const struct { int code; const char *text; } names[] = {
        { MBEDTLS_ERR_X509_CERT_VERIFY_FAILED,     "Certificate rejected" },
        { MBEDTLS_ERR_SSL_FATAL_ALERT_MESSAGE,     "Server sent an alert" },
        { MBEDTLS_ERR_SSL_HANDSHAKE_FAILURE,       "Handshake failed" },
        { MBEDTLS_ERR_SSL_BAD_PROTOCOL_VERSION,    "No common TLS version" },
        { MBEDTLS_ERR_SSL_ALLOC_FAILED,            "Out of memory" },
        { MBEDTLS_ERR_SSL_CONN_EOF,                "Connection closed" },
        { NET_RECV_FAILED,            "Receive failed" },
        { NET_SEND_FAILED,            "Send failed" },
        { MBEDTLS_ERR_SSL_INVALID_RECORD,          "Bad TLS record" },
    };
    unsigned i;
    const char *txt = "TLS error";
    char *d = t->info.error;
    t->info.last_error = ret;
    for (i = 0; i < sizeof names / sizeof names[0]; i++)
        if (names[i].code == ret)
            txt = names[i].text;
    while (*txt && d < t->info.error + sizeof t->info.error - 1)
        *d++ = *txt++;
    *d = 0;
}

static int to_hb(tls_session_t *t, int ret)
{
    if (ret == MBEDTLS_ERR_SSL_WANT_READ || ret == MBEDTLS_ERR_SSL_WANT_WRITE)
        return -HB_EAGAIN;
    remember(t, ret);
    if (ret == MBEDTLS_ERR_X509_CERT_VERIFY_FAILED) {
        uint32_t f = mbedtls_ssl_get_verify_result(&t->ssl);
        t->info.verify_flags = f;
        return (f & (MBEDTLS_X509_BADCERT_EXPIRED | MBEDTLS_X509_BADCERT_FUTURE)) ? -HB_ETLS_TIME
                                                                                  : -HB_ETLS_CERT;
    }
    if (ret == MBEDTLS_ERR_SSL_ALLOC_FAILED)
        return -HB_ENOMEM;
    return -HB_ETLS;
}

/* ---- Session calls (each runs on the private stack) ------------------------------------- */

static tls_session_t *session(int tls)
{
    return tls >= 0 && tls < HB_TLS_MAX && s_sess[tls].used ? &s_sess[tls] : NULL;
}

static int same_host(const char *a, const char *b)
{
    while (*a && *a == *b) { a++; b++; }
    return *a == *b;
}

static cached_t *cache_find(const char *host)
{
    int i;
    for (i = 0; i < SESSION_CACHE; i++)
        if (s_cache[i].used && same_host(s_cache[i].host, host))
            return &s_cache[i];
    return NULL;
}

static void cache_drop(cached_t *c)
{
    if (c->used)
        mbedtls_ssl_session_free(&c->sess);
    c->used = 0;
}

/* Keep the session of a connection that just received (TLS 1.3) or negotiated (TLS 1.2)
 * a ticket. Host names longer than HOST_MAX are not cached. */
static void cache_store(tls_session_t *t)
{
    mbedtls_ssl_session tmp;
    cached_t *slot = cache_find(t->host);
    int i;
    if (!t->host[0])
        return;
    mbedtls_ssl_session_init(&tmp);
    if (mbedtls_ssl_get_session(&t->ssl, &tmp) != 0) {
        mbedtls_ssl_session_free(&tmp);
        return;
    }
    if (!slot) {
        slot = &s_cache[0];
        for (i = 0; i < SESSION_CACHE; i++) {
            if (!s_cache[i].used) { slot = &s_cache[i]; break; }
            if (s_cache[i].stamp < slot->stamp) slot = &s_cache[i];
        }
    }
    cache_drop(slot);
    for (i = 0; t->host[i]; i++)
        slot->host[i] = t->host[i];
    slot->host[i] = 0;
    slot->sess = tmp;                      /* the cache owns tmp's buffers now */
    slot->stamp = ++s_stamp;
    slot->used = 1;
    NETD_LOG("TLSSAVE ", (uint32_t)slot->sess.MBEDTLS_PRIVATE(tls_version), 0);
}

typedef struct { tls_session_t *t; int sock; const char *host; const void *cbuf; void *buf; uint32_t len; } call_t;

static int open_task(void *p)
{
    call_t *c = p;
    tls_session_t *t = c->t;
    int r;
    mbedtls_ssl_init(&t->ssl);
    r = mbedtls_ssl_setup(&t->ssl, &s_conf);
    if (r == 0)
        r = mbedtls_ssl_set_hostname(&t->ssl, c->host);
    if (r != 0) {
        mbedtls_ssl_free(&t->ssl);
        return r;
    }
    mbedtls_ssl_set_bio(&t->ssl, t, bio_send, bio_recv, NULL);
    {   /* resume a saved session when there is one; tickets are single use, so it is consumed */
        cached_t *cs;
        unsigned i;
        for (i = 0; c->host[i] && i < HOST_MAX - 1; i++)
            t->host[i] = c->host[i];
        t->host[i] = 0;
        if (c->host[i])
            t->host[0] = 0;                    /* name too long to cache */
        cs = t->host[0] ? cache_find(t->host) : NULL;
        if (cs) {
            t->offered = mbedtls_ssl_set_session(&t->ssl, &cs->sess) == 0;
            cache_drop(cs);
        }
    }
    return 0;
}

int netd_tls_open(int sock, const char *host)
{
    int id, r;
    call_t c;
    if (!host || !*host || sock < 0)
        return -HB_EINVAL;
    if (s_busy)
        return -HB_EAGAIN;
    for (id = 0; id < HB_TLS_MAX && s_sess[id].used; id++) { }
    if (id == HB_TLS_MAX)
        return -HB_ENOMEM;
    s_busy = 1;
    r = ensure_ready();
    if (r == 0) {
        tls_session_t *t = &s_sess[id];
        uint32_t i;
        for (i = 0; i < sizeof *t; i++) ((uint8_t *)t)[i] = 0;
        t->sock = sock;
        c.t = t; c.sock = sock; c.host = host;
        r = open_task(&c);
        if (r == 0)
            t->used = 1;
        else
            r = -HB_ENOMEM;
    }
    s_busy = 0;
    return r == 0 ? id : r;
}

static int handshake_task(void *p)
{
    call_t *c = p;
    int r;
    r = mbedtls_ssl_handshake(&c->t->ssl);
    NETD_LOG("TLSHS   ", (uint32_t)r, (uint32_t)c->t->ssl.MBEDTLS_PRIVATE(state));
    return r;
}

int netd_tls_handshake(int tls)
{
    tls_session_t *t = session(tls);
    call_t c;
    int r;
    if (!t)
        return -HB_EBADF;
    if (t->done)
        return 0;
    if (s_busy)
        return -HB_EAGAIN;
    s_busy = 1;
    c.t = t;
    s_cur = t;
    r = handshake_task(&c);
    s_cur = NULL;
    s_busy = 0;
    if (r == 0) {
        const char *v = mbedtls_ssl_get_version(&t->ssl);
        t->done = 1;
        t->info.version = v && v[4] == '1' && v[5] == '.' && v[6] == '3' ? HB_TLS_VERSION_13
                                                                          : HB_TLS_VERSION_12;
        t->info.cipher = (uint32_t)mbedtls_ssl_get_ciphersuite_id_from_ssl(&t->ssl);
        t->info.resumed = t->offered && !t->verified;
        if (t->info.version == HB_TLS_VERSION_12)
            cache_store(t);                    /* TLS 1.3 saves when its ticket arrives (read_task) */
        NETD_LOG("TLSUP   ", t->info.version, t->info.cipher);
        NETD_LOG("TLSMEM  ", arena_peak(), t->info.resumed);
        return 0;
    }
    r = to_hb(t, r);
    if (r != -HB_EAGAIN)
        NETD_LOG("TLSFAIL ", (uint32_t)t->info.last_error, (uint32_t)(-r));
    return r;
}

static int write_task(void *p)
{
    call_t *c = p;
    return mbedtls_ssl_write(&c->t->ssl, c->cbuf, c->len);
}

int netd_tls_send(int tls, const void *buf, uint32_t len)
{
    tls_session_t *t = session(tls);
    call_t c;
    int r;
    if (!t || !t->done)
        return -HB_ENOTCONN;
    if (s_busy)
        return -HB_EAGAIN;
    s_busy = 1;
    c.t = t; c.cbuf = buf; c.len = len;
    r = write_task(&c);
    s_busy = 0;
    return r >= 0 ? r : to_hb(t, r);
}

static int read_task(void *p)
{
    call_t *c = p;
    int r;
    do {
        r = mbedtls_ssl_read(&c->t->ssl, c->buf, c->len);
        if (r == MBEDTLS_ERR_SSL_RECEIVED_NEW_SESSION_TICKET)
            cache_store(c->t);                 /* TLS 1.3: the server's resumption ticket */
    } while (r == MBEDTLS_ERR_SSL_RECEIVED_NEW_SESSION_TICKET);
    return r;
}

int netd_tls_recv(int tls, void *buf, uint32_t len)
{
    tls_session_t *t = session(tls);
    call_t c;
    int r;
    if (!t || !t->done)
        return -HB_ENOTCONN;
    if (s_busy)
        return -HB_EAGAIN;
    s_busy = 1;
    c.t = t; c.buf = buf; c.len = len;
    r = read_task(&c);
    s_busy = 0;
    if (r >= 0)
        return r;
    if (r == MBEDTLS_ERR_SSL_PEER_CLOSE_NOTIFY || r == MBEDTLS_ERR_SSL_CONN_EOF)
        return 0;
    return to_hb(t, r);
}

static int close_task(void *p)
{
    call_t *c = p;
    if (c->len)                                  /* a clean close needs the link: best effort */
        mbedtls_ssl_close_notify(&c->t->ssl);
    mbedtls_ssl_free(&c->t->ssl);
    return 0;
}

static int free_session(tls_session_t *t, int notify)
{
    call_t c;
    c.t = t; c.len = notify && t->done;
    close_task(&c);
    t->used = 0;
    return 0;
}

int netd_tls_close(int tls)
{
    tls_session_t *t = session(tls);
    if (!t)
        return -HB_EBADF;
    if (s_busy)
        return -HB_EAGAIN;
    s_busy = 1;
    free_session(t, 1);
    s_busy = 0;
    return 0;
}

int netd_tls_info(int tls, hb_tls_info_t *out)
{
    tls_session_t *t = session(tls);
    if (!t || !out)
        return -HB_EBADF;
    *out = t->info;
    return 0;
}

/* The resident calls this when an app exits, right before closing its sockets. */
void netd_tls_close_all(void)
{
    int i;
    if (s_busy)
        return;
    s_busy = 1;
    for (i = 0; i < HB_TLS_MAX; i++)
        if (s_sess[i].used)
            free_session(&s_sess[i], 0);
    s_busy = 0;
}
